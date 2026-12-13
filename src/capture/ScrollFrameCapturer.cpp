#include "ScrollFrameCapturer.h"
#include "ScreenCapturer.h"
#include <QDBusConnection>
#include <QDBusInterface>
#include <QDBusObjectPath>
#include <QDBusReply>
#include <QDebug>
#include <QPixmap>
#include <mutex>

#ifdef HAVE_PIPEWIRE
#include <pipewire/pipewire.h>
#include <spa/param/video/format-utils.h>
#include <spa/pod/builder.h>

static std::once_flag s_pwInitOnce;
#endif

ScrollFrameCapturer::ScrollFrameCapturer(QObject *parent)
    : QObject(parent) {
    m_mailboxTimer = new QTimer(this);
    m_mailboxTimer->setInterval(38); // ~26 fps smooth stitch polling
    connect(m_mailboxTimer, &QTimer::timeout, this, &ScrollFrameCapturer::onPollMailbox);

    m_x11Timer = new QTimer(this);
    m_x11Timer->setInterval(50); // 20 fps on X11
    connect(m_x11Timer, &QTimer::timeout, this, &ScrollFrameCapturer::onX11GrabTick);
}

ScrollFrameCapturer::~ScrollFrameCapturer() {
    stop();
}

void ScrollFrameCapturer::start(QScreen *screen, const QRect &globalLogicalRect) {
    stop();

    if (!screen || !globalLogicalRect.isValid() || globalLogicalRect.width() < 16 || globalLogicalRect.height() < 32) {
        emit captureError("长截图区域无效或过小");
        return;
    }

    m_screen = screen;
    m_globalRect = globalLogicalRect;
    m_running.store(true);

    if (ScreenCapturer::isWayland()) {
        if (!startMutterPipeWire(globalLogicalRect)) {
            m_running.store(false);
            emit captureError("当前 Wayland 桌面环境暂不支持 Mutter+PipeWire 连续区域捕获");
        }
    } else {
        // X11 direct window grab
        onX11GrabTick(); // Grab Frame 0 immediately
        m_x11Timer->start();
    }
}

void ScrollFrameCapturer::stop() {
    m_running.store(false);
    m_pwActive.store(false);

    if (m_mailboxTimer) m_mailboxTimer->stop();
    if (m_x11Timer) m_x11Timer->stop();

    if (m_pwThread) {
        m_pwThread->wait(1500);
        delete m_pwThread;
        m_pwThread = nullptr;
    }

    stopMutterSession();

    {
        QMutexLocker locker(&m_frameMutex);
        m_pendingFrame = QImage();
        m_hasPendingFrame = false;
    }
}

void ScrollFrameCapturer::stopMutterSession() {
    if (m_signalConnected && !m_streamPath.isEmpty()) {
        QDBusConnection::sessionBus().disconnect(
            "org.gnome.Mutter.ScreenCast",
            m_streamPath,
            "org.gnome.Mutter.ScreenCast.Stream",
            "PipeWireStreamAdded",
            this,
            SLOT(onMutterPipeWireStreamAdded(uint))
        );
        m_signalConnected = false;
    }

    if (!m_sessionPath.isEmpty()) {
        QDBusInterface session(
            "org.gnome.Mutter.ScreenCast",
            m_sessionPath,
            "org.gnome.Mutter.ScreenCast.Session",
            QDBusConnection::sessionBus()
        );
        if (session.isValid()) {
            session.call("Stop");
        }
        m_sessionPath.clear();
    }
    m_streamPath.clear();
}

bool ScrollFrameCapturer::startMutterPipeWire(const QRect &rect) {
#ifdef HAVE_PIPEWIRE
    QDBusInterface mutter(
        "org.gnome.Mutter.ScreenCast",
        "/org/gnome/Mutter/ScreenCast",
        "org.gnome.Mutter.ScreenCast",
        QDBusConnection::sessionBus()
    );

    if (!mutter.isValid()) {
        qWarning() << "[ScrollCapture] org.gnome.Mutter.ScreenCast is not available";
        return false;
    }

    QDBusReply<QDBusObjectPath> sessionReply = mutter.call("CreateSession", QVariantMap());
    if (!sessionReply.isValid()) {
        qWarning() << "[ScrollCapture] CreateSession failed:" << sessionReply.error().message();
        return false;
    }
    m_sessionPath = sessionReply.value().path();

    QDBusInterface session(
        "org.gnome.Mutter.ScreenCast",
        m_sessionPath,
        "org.gnome.Mutter.ScreenCast.Session",
        QDBusConnection::sessionBus()
    );

    QVariantMap recordProps;
    recordProps["cursor-mode"] = static_cast<uint>(0); // Hidden cursor: clean frames while scrolling inside rect!

    QDBusReply<QDBusObjectPath> streamReply = session.call(
        "RecordArea",
        rect.x(),
        rect.y(),
        rect.width(),
        rect.height(),
        recordProps
    );

    if (!streamReply.isValid()) {
        qWarning() << "[ScrollCapture] RecordArea failed:" << streamReply.error().message();
        stopMutterSession();
        return false;
    }
    m_streamPath = streamReply.value().path();

    m_signalConnected = QDBusConnection::sessionBus().connect(
        "org.gnome.Mutter.ScreenCast",
        m_streamPath,
        "org.gnome.Mutter.ScreenCast.Stream",
        "PipeWireStreamAdded",
        this,
        SLOT(onMutterPipeWireStreamAdded(uint))
    );

    if (!m_signalConnected) {
        qWarning() << "[ScrollCapture] Failed to connect PipeWireStreamAdded signal";
        stopMutterSession();
        return false;
    }

    session.call("Start");
    return true;
#else
    Q_UNUSED(rect);
    return false;
#endif
}

void ScrollFrameCapturer::onMutterPipeWireStreamAdded(uint nodeId) {
    if (!m_running.load() || nodeId == 0) return;
    qDebug() << "[ScrollCapture] PipeWire stream ready, nodeId =" << nodeId;
    startPipeWireWorker(nodeId);
}

void ScrollFrameCapturer::startPipeWireWorker(uint nodeId) {
#ifdef HAVE_PIPEWIRE
    if (m_pwThread) return;

    m_pwActive.store(true);
    m_mailboxTimer->start();

    m_pwThread = QThread::create([this, nodeId]() {
        std::call_once(s_pwInitOnce, []() {
            pw_init(nullptr, nullptr);
        });

        struct pw_main_loop *pwLoop = pw_main_loop_new(nullptr);
        if (!pwLoop) {
            qWarning() << "[ScrollCapture] Failed to create pw_main_loop";
            return;
        }

        struct pw_loop *loop = pw_main_loop_get_loop(pwLoop);
        struct pw_context *pwCtx = pw_context_new(loop, nullptr, 0);
        struct pw_core *pwCore = pwCtx ? pw_context_connect(pwCtx, nullptr, 0) : nullptr;
        if (!pwCore) {
            qWarning() << "[ScrollCapture] Failed to connect PipeWire core";
            if (pwCtx) pw_context_destroy(pwCtx);
            pw_main_loop_destroy(pwLoop);
            return;
        }

        struct StreamState {
            ScrollFrameCapturer *owner = nullptr;
            struct pw_stream *stream = nullptr;
            int width = 0;
            int height = 0;
            uint32_t spaFormat = SPA_VIDEO_FORMAT_BGRx;
        } state;
        state.owner = this;

        static const struct pw_stream_events events = {
            PW_VERSION_STREAM_EVENTS,
            .param_changed = [](void *data, uint32_t id, const struct spa_pod *param) {
                if (!param || id != SPA_PARAM_Format) return;
                auto *st = static_cast<StreamState *>(data);
                struct spa_video_info_raw info;
                if (spa_format_video_raw_parse(param, &info) < 0) return;
                st->width = static_cast<int>(info.size.width);
                st->height = static_cast<int>(info.size.height);
                st->spaFormat = info.format;
                qDebug() << "[ScrollCapture] Negotiated PipeWire format:"
                         << st->width << "x" << st->height << "fmt:" << st->spaFormat;
            },
            .process = [](void *data) {
                auto *st = static_cast<StreamState *>(data);
                struct pw_buffer *b = pw_stream_dequeue_buffer(st->stream);
                if (!b) return;

                struct spa_buffer *buf = b->buffer;
                if (buf->datas[0].data != nullptr && st->width > 0 && st->height > 0) {
                    int stride = buf->datas[0].chunk->stride;
                    if (stride <= 0) stride = st->width * 4;

                    QImage frame;
                    if (st->spaFormat == SPA_VIDEO_FORMAT_BGRx || st->spaFormat == SPA_VIDEO_FORMAT_BGRA) {
                        frame = QImage(
                            static_cast<const uchar *>(buf->datas[0].data),
                            st->width,
                            st->height,
                            stride,
                            QImage::Format_RGB32
                        ).copy();
                    } else {
                        // RGBx / RGBA -> convert to Format_RGB32
                        frame = QImage(
                            static_cast<const uchar *>(buf->datas[0].data),
                            st->width,
                            st->height,
                            stride,
                            QImage::Format_RGBX8888
                        ).convertToFormat(QImage::Format_RGB32);
                    }

                    if (!frame.isNull()) {
                        QMutexLocker locker(&st->owner->m_frameMutex);
                        st->owner->m_pendingFrame = std::move(frame);
                        st->owner->m_hasPendingFrame = true;
                    }
                }

                pw_stream_queue_buffer(st->stream, b);
            }
        };

        struct pw_properties *props = pw_properties_new(
            PW_KEY_MEDIA_TYPE, "Video",
            PW_KEY_MEDIA_CATEGORY, "Capture",
            PW_KEY_MEDIA_ROLE, "Screen",
            nullptr
        );

        struct spa_hook streamListener;
        state.stream = pw_stream_new(pwCore, "pixpin-scroll-capture", props);
        pw_stream_add_listener(state.stream, &streamListener, &events, &state);

        uint8_t buffer[1024];
        struct spa_pod_builder pb = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
        const struct spa_pod *params[1];
        params[0] = reinterpret_cast<const struct spa_pod *>(spa_pod_builder_add_object(&pb,
            SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat,
            SPA_FORMAT_mediaType,    SPA_POD_Id(SPA_MEDIA_TYPE_video),
            SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
            SPA_FORMAT_VIDEO_format, SPA_POD_CHOICE_ENUM_Id(4,
                                        SPA_VIDEO_FORMAT_BGRx,
                                        SPA_VIDEO_FORMAT_BGRA,
                                        SPA_VIDEO_FORMAT_RGBx,
                                        SPA_VIDEO_FORMAT_RGBA)
        ));

        pw_stream_connect(
            state.stream,
            PW_DIRECTION_INPUT,
            nodeId,
            static_cast<enum pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS),
            params, 1
        );

        // Iterate PipeWire loop cleanly with short timeout so stop() returns within 20ms
        while (m_pwActive.load()) {
            pw_loop_iterate(loop, 20);
        }

        pw_stream_destroy(state.stream);
        pw_core_disconnect(pwCore);
        pw_context_destroy(pwCtx);
        pw_main_loop_destroy(pwLoop);
    });

    m_pwThread->start();
#else
    Q_UNUSED(nodeId);
#endif
}

void ScrollFrameCapturer::onPollMailbox() {
    if (!m_running.load()) return;

    QImage frame;
    {
        QMutexLocker locker(&m_frameMutex);
        if (!m_hasPendingFrame) return;
        frame = std::move(m_pendingFrame);
        m_hasPendingFrame = false;
    }

    if (!frame.isNull()) {
        emit frameCaptured(frame);
    }
}

void ScrollFrameCapturer::onX11GrabTick() {
    if (!m_running.load() || !m_screen) return;

    QRect screenGeo = m_screen->geometry();
    int localX = m_globalRect.x() - screenGeo.x();
    int localY = m_globalRect.y() - screenGeo.y();
    QPixmap pm = m_screen->grabWindow(0, localX, localY, m_globalRect.width(), m_globalRect.height());
    if (!pm.isNull()) {
        emit frameCaptured(pm.toImage());
    }
}
