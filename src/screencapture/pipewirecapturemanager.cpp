// SPDX-FileCopyrightText: 2026 Renato Oliveira <renatorroliveira@gmail.com>
// SPDX-License-Identifier: GPL-2.0-or-later

#include "pipewirecapturemanager.h"

#include "framecrop.h"

#include <KConfigGroup>
#include <KLocalizedString>
#include <KSharedConfig>

#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusObjectPath>
#include <QDBusPendingCallWatcher>
#include <QDBusReply>
#include <QDBusUnixFileDescriptor>
#include <QGuiApplication>
#include <QScreen>
#include <QVariantMap>

#include <pipewire/pipewire.h>
#include <spa/buffer/meta.h>
#include <spa/param/param.h>
#include <spa/param/props.h>
#include <spa/param/video/format-utils.h>

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>

// Byte size of a cursor-metadata block sized for an embedded bitmap up to WxH.
// KMag never reads the cursor bitmap (cursor_mode = METADATA), but the param
// must advertise a size range the server accepts.
#define KMAG_CURSOR_META_SIZE(w, h) \
    (sizeof(struct spa_meta_cursor) + sizeof(struct spa_meta_bitmap) + (w) * (h) * 4)

// ---- File-scope opaque private state --------------------------------------------

struct PipeWireBackendPrivate {
    PipeWireCaptureManager *manager = nullptr;
    pw_thread_loop *loop = nullptr;
    pw_context *ctx = nullptr;
    pw_core *core = nullptr;
    pw_registry *registry = nullptr;
    pw_proxy *node = nullptr;
    pw_stream *stream = nullptr;
    spa_hook registryHook{};
    spa_hook nodeHook{};
    spa_hook streamHook{};
    std::uint32_t nodeId = 0;
    spa_video_info_raw fmt{};
    bool haveFormat = false;
};

namespace
{
constexpr char kPortalSvc[] = "org.freedesktop.portal.Desktop";
constexpr char kPortalPath[] = "/org/freedesktop/portal/desktop";
constexpr char kScIface[] = "org.freedesktop.portal.ScreenCast";
constexpr char kReqIface[] = "org.freedesktop.portal.Request";
constexpr char kSessionIface[] = "org.freedesktop.portal.Session";

QImage::Format toQtFormat(std::uint32_t spaFmt)
{
    // On little-endian, QImage::Format_ARGB32 raw bytes are B,G,R,A == SPA BGRA.
    switch (spaFmt) {
    case SPA_VIDEO_FORMAT_BGRA: return QImage::Format_ARGB32;
    case SPA_VIDEO_FORMAT_BGRx: return QImage::Format_RGB32;
    case SPA_VIDEO_FORMAT_RGBA: return QImage::Format_RGBA8888;
    case SPA_VIDEO_FORMAT_RGBx: return QImage::Format_RGBX8888;
    default: return QImage::Format_ARGB32;
    }
}

// ---- PipeWire C callbacks (run on the PipeWire thread) --------------------------

void onParamChanged(void *data, std::uint32_t id, const struct spa_pod *param)
{
    auto *d = static_cast<PipeWireBackendPrivate *>(data);
    if (!param || id != SPA_PARAM_Format) {
        return;
    }
    std::uint32_t mt = 0;
    std::uint32_t mst = 0;
    if (spa_format_parse(param, &mt, &mst) < 0) {
        return;
    }
    if (mt != SPA_MEDIA_TYPE_video || mst != SPA_MEDIA_SUBTYPE_raw) {
        return;
    }
    spa_format_video_raw_parse(param, &d->fmt);
    d->haveFormat = true;

    // NVIDIA dmabuf workaround: advertise only MemFd|MemPtr so the server uses shm.
    std::uint8_t b[1024];
    struct spa_pod_builder pb = SPA_POD_BUILDER_INIT(b, sizeof(b));
    const struct spa_pod *params[1];
    params[0] = static_cast<const struct spa_pod *>(spa_pod_builder_add_object(&pb,
        SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
        SPA_PARAM_BUFFERS_dataType,
        SPA_POD_CHOICE_FLAGS_Int((1 << SPA_DATA_MemFd) | (1 << SPA_DATA_MemPtr))));
    pw_stream_update_params(d->stream, params, 1);
}

void onProcess(void *data)
{
    auto *d = static_cast<PipeWireBackendPrivate *>(data);
    struct pw_buffer *pb = pw_stream_dequeue_buffer(d->stream);
    if (!pb) {
        return;
    }
    struct spa_buffer *buf = pb->buffer;
    struct spa_data *sd = &buf->datas[0];
    struct spa_chunk *c = sd->chunk;

    // Cursor position metadata (cursor_mode = METADATA): present on every buffer
    // while the pointer is on the captured output, in physical stream pixels.
    QPoint cursorPos;
    bool cursorValid = false;
    struct spa_meta_cursor *mc = static_cast<struct spa_meta_cursor *>(
        spa_buffer_find_meta_data(buf, SPA_META_Cursor, sizeof(struct spa_meta_cursor)));
    if (mc && spa_meta_cursor_is_valid(mc)) {
        cursorPos = QPoint(mc->position.x, mc->position.y);
        cursorValid = true;
    }

    // A buffer without a usable picture still reports the pointer: KWin marks the
    // ones it sends for a mere pointer movement as corrupted.
    QImage frame;
    if (d->haveFormat && c && c->size > 0 && !(c->flags & SPA_CHUNK_FLAG_CORRUPTED)
        && sd->type != SPA_DATA_DmaBuf && sd->data) {
        const uchar *pixels = static_cast<const uchar *>(sd->data) + c->offset;
        const int w = static_cast<int>(d->fmt.size.width);
        const int h = static_cast<int>(d->fmt.size.height);
        const int stride = c->stride > 0 ? c->stride : w * 4;
        frame = QImage(pixels, w, h, stride, toQtFormat(d->fmt.format)).copy();
    }
    pw_stream_queue_buffer(d->stream, pb);

    d->manager->publishFrame(frame, cursorPos, cursorValid);
}

void onStateChanged(void *data, enum pw_stream_state, enum pw_stream_state state,
                    const char *error)
{
    auto *d = static_cast<PipeWireBackendPrivate *>(data);
    // "unconnected" means that the connection to PipeWire is gone
    if (state == PW_STREAM_STATE_ERROR || state == PW_STREAM_STATE_UNCONNECTED) {
        d->manager->publishStreamError(QString::fromUtf8(error));
    }
}

// When the shared output goes away the stream is merely paused, so watch the node.
void onGlobalRemoved(void *data, std::uint32_t id)
{
    auto *d = static_cast<PipeWireBackendPrivate *>(data);
    if (id == d->nodeId) {
        d->manager->publishStreamError(QString());
    }
}

void onNodeInfo(void *data, const struct pw_node_info *info)
{
    auto *d = static_cast<PipeWireBackendPrivate *>(data);
    const char *name = info && info->props ? spa_dict_lookup(info->props, PW_KEY_MEDIA_NAME) : nullptr;
    if (name) {
        d->manager->publishStreamName(QString::fromUtf8(name));
    }
}

const pw_stream_events kStreamEvents = [] {
    pw_stream_events events{};
    events.version = PW_VERSION_STREAM_EVENTS;
    events.state_changed = onStateChanged;
    events.param_changed = onParamChanged;
    events.process = onProcess;
    return events;
}();

const pw_registry_events kRegistryEvents = [] {
    pw_registry_events events{};
    events.version = PW_VERSION_REGISTRY_EVENTS;
    events.global_remove = onGlobalRemoved;
    return events;
}();

const pw_node_events kNodeEvents = [] {
    pw_node_events events{};
    events.version = PW_VERSION_NODE_EVENTS;
    events.info = onNodeInfo;
    return events;
}();
} // namespace

// ---- Portal session --------------------------------------------------------------

/// Asks the ScreenCast portal for one monitor and keeps the session. Closes the
/// session, and thereby the stream, when destroyed.
class PortalSession : public QObject
{
    Q_OBJECT
public:
    PortalSession(QString restoreToken, QObject *parent)
        : QObject(parent)
        , m_bus(QDBusConnection::sessionBus())
        , m_restoreToken(std::move(restoreToken))
    {
    }

    ~PortalSession() override
    {
        if (!m_session.isEmpty()) {
            m_bus.send(QDBusMessage::createMethodCall(QLatin1String(kPortalSvc), m_session,
                                                      QLatin1String(kSessionIface), QStringLiteral("Close")));
        }
    }

    void open()
    {
        // Known in advance, so that the session can be closed without waiting for the
        // response.
        const QString token = uniqueToken();
        m_session = objectPath(QStringLiteral("session"), token);
        m_bus.connect(QLatin1String(kPortalSvc), m_session, QLatin1String(kSessionIface),
                      QStringLiteral("Closed"), this, SIGNAL(closed()));
        call(QStringLiteral("CreateSession"), SLOT(onCreate(QDBusMessage)), {},
             {{QStringLiteral("session_handle_token"), token}});
    }

Q_SIGNALS:
    /// @p position and @p size are those of what is shared on the logical desktop, as
    /// far as known. The receiver takes over @p pipewireFd.
    void opened(int pipewireFd, uint nodeId, std::optional<QPoint> position, const QSize &size,
                const QString &restoreToken);
    void failed(const QString &message);
    /// The desktop ended the session, e.g. because the user stopped sharing.
    void closed();

private Q_SLOTS:
    void onCreate(const QDBusMessage &response)
    {
        QVariantMap results;
        if (!accepted(response, &results)) {
            return;
        }
        QVariantMap options{
            {QStringLiteral("types"), uint(1)}, // MONITOR
            {QStringLiteral("multiple"), false},
            {QStringLiteral("cursor_mode"), uint(4)}, // METADATA (position only)
            {QStringLiteral("persist_mode"), uint(2)}, // persist until revoked
        };
        if (!m_restoreToken.isEmpty()) {
            options.insert(QStringLiteral("restore_token"), m_restoreToken);
        }
        call(QStringLiteral("SelectSources"), SLOT(onSelect(QDBusMessage)), {sessionPath()}, options);
    }

    void onSelect(const QDBusMessage &response)
    {
        QVariantMap results;
        if (accepted(response, &results)) {
            call(QStringLiteral("Start"), SLOT(onStart(QDBusMessage)), {sessionPath(), QString()}, {});
        }
    }

    void onStart(const QDBusMessage &response)
    {
        QVariantMap results;
        if (!accepted(response, &results)) {
            return;
        }

        std::optional<uint> nodeId;
        std::optional<QPoint> position;
        QSize size;
        const QDBusArgument streams = results.value(QStringLiteral("streams")).value<QDBusArgument>();
        streams.beginArray();
        while (!streams.atEnd()) {
            uint node = 0;
            QVariantMap properties;
            streams.beginStructure();
            streams >> node >> properties;
            streams.endStructure();
            if (!nodeId) {
                nodeId = node;
                const QVariant at = properties.value(QStringLiteral("position"));
                if (at.isValid()) {
                    position = qdbus_cast<QPoint>(at);
                }
                size = qdbus_cast<QSize>(properties.value(QStringLiteral("size")));
            }
        }
        streams.endArray();
        if (!nodeId) {
            Q_EMIT failed(i18n("The desktop did not share any screen."));
            return;
        }

        QDBusMessage request = QDBusMessage::createMethodCall(
            QLatin1String(kPortalSvc), QLatin1String(kPortalPath),
            QLatin1String(kScIface), QStringLiteral("OpenPipeWireRemote"));
        request.setArguments({sessionPath(), QVariantMap()});
        const QDBusReply<QDBusUnixFileDescriptor> reply = m_bus.call(request);
        if (!reply.isValid()) {
            Q_EMIT failed(serviceError(reply.error().message()));
            return;
        }
        Q_EMIT opened(::fcntl(reply.value().fileDescriptor(), F_DUPFD_CLOEXEC, 3), *nodeId, position, size,
                      results.value(QStringLiteral("restore_token")).toString());
    }

private:
    // Unique among all windows of this process, which share a D-Bus connection.
    static QString uniqueToken()
    {
        static int counter = 0;
        return QStringLiteral("kmag%1_%2").arg(::getpid()).arg(++counter);
    }

    // The portal defines the paths of requests and sessions like this.
    QString objectPath(const QString &kind, const QString &token) const
    {
        QString sender = m_bus.baseService().mid(1);
        sender.replace(QLatin1Char('.'), QLatin1Char('_'));
        return QStringLiteral("/org/freedesktop/portal/desktop/%1/%2/%3").arg(kind, sender, token);
    }

    QVariant sessionPath() const { return QVariant::fromValue(QDBusObjectPath(m_session)); }

    static QString serviceError(const QString &details)
    {
        return i18n("The screen sharing service of the desktop reported an error: %1", details);
    }

    /// Calls a portal method, whose outcome arrives as a Response signal.
    void call(const QString &method, const char *responseSlot, QVariantList arguments, QVariantMap options)
    {
        const QString token = uniqueToken();
        m_bus.connect(QLatin1String(kPortalSvc), objectPath(QStringLiteral("request"), token),
                      QLatin1String(kReqIface), QStringLiteral("Response"), this, responseSlot);

        options.insert(QStringLiteral("handle_token"), token);
        arguments.append(options);
        QDBusMessage request = QDBusMessage::createMethodCall(
            QLatin1String(kPortalSvc), QLatin1String(kPortalPath), QLatin1String(kScIface), method);
        request.setArguments(arguments);
        // Without a portal there is no Response, only an error reply.
        auto *watcher = new QDBusPendingCallWatcher(m_bus.asyncCall(request), this);
        connect(watcher, &QDBusPendingCallWatcher::finished, this, [this](QDBusPendingCallWatcher *w) {
            w->deleteLater();
            if (w->isError()) {
                Q_EMIT failed(serviceError(w->error().message()));
            }
        });
    }

    bool accepted(const QDBusMessage &response, QVariantMap *results)
    {
        const QVariantList arguments = response.arguments();
        const uint code = arguments.value(0).toUInt();
        if (code == 1) {
            Q_EMIT failed(i18n("The request to share the screen was cancelled. KMag needs this permission. "
                               "Restart KMag to be asked again."));
        } else if (code != 0) {
            Q_EMIT failed(i18n("The desktop refused to share the screen."));
        } else {
            *results = qdbus_cast<QVariantMap>(arguments.value(1));
        }
        return code == 0;
    }

    QDBusConnection m_bus;
    QString m_restoreToken;
    QString m_session;
};

// ---- Manager ---------------------------------------------------------------------

PipeWireCaptureManager::PipeWireCaptureManager(QObject *parent)
    : ScreenCaptureManager(parent)
    , d(new PipeWireBackendPrivate)
{
    d->manager = this;
}

PipeWireCaptureManager::~PipeWireCaptureManager()
{
    stop();
    delete d;
}

QString PipeWireCaptureManager::backendName() const
{
    return QStringLiteral("Wayland/PipeWire-portal");
}

void PipeWireCaptureManager::start()
{
    m_session = new PortalSession(readRestoreToken(), this);
    connect(m_session, &PortalSession::failed, this, &PipeWireCaptureManager::fail);
    connect(m_session, &PortalSession::closed, this, [this] {
        publishStreamError(QString());
    });
    connect(m_session, &PortalSession::opened, this,
            [this](int fd, uint nodeId, std::optional<QPoint> position, const QSize &size,
                   const QString &restoreToken) {
        if (!restoreToken.isEmpty()) {
            writeRestoreToken(restoreToken);
        }
        m_position = position;
        m_size = size;
        if (!startPipeWire(fd, nodeId)) {
            fail(i18n("Failed to start the PipeWire stream."));
        }
    });
    m_session->open();
}

void PipeWireCaptureManager::stop()
{
    if (m_session) {
        m_session->disconnect(this);
        m_session->deleteLater(); // may be the sender of the signal that got us here
        m_session = nullptr;
    }

    if (d->loop) {
        pw_thread_loop_lock(d->loop);
        if (d->node) {
            spa_hook_remove(&d->nodeHook);
            pw_proxy_destroy(d->node);
            d->node = nullptr;
        }
        if (d->registry) {
            spa_hook_remove(&d->registryHook);
            pw_proxy_destroy(reinterpret_cast<pw_proxy *>(d->registry));
            d->registry = nullptr;
        }
        if (d->stream) {
            spa_hook_remove(&d->streamHook); // this end is not an error
            pw_stream_destroy(d->stream);
            d->stream = nullptr;
        }
        if (d->core) {
            pw_core_disconnect(d->core);
            d->core = nullptr;
        }
        pw_thread_loop_unlock(d->loop);
        pw_thread_loop_stop(d->loop);
        if (d->ctx) {
            pw_context_destroy(d->ctx);
            d->ctx = nullptr;
        }
        pw_thread_loop_destroy(d->loop);
        d->loop = nullptr;
    }

    // The PW thread is now joined (loop destroyed) so no callback can run; safe to
    // take m_mutex without risking the loop-lock/m_mutex ordering. Clear the stale
    // frame so getFrame() returns null after teardown instead of a frozen image.
    QMutexLocker lock(&m_mutex);
    m_latestFrame = QImage();
    m_haveCursor = false;
}

void PipeWireCaptureManager::publishFrame(const QImage &fullFrame,
                                          const QPoint &cursorPhysical, bool cursorValid)
{
    QMutexLocker lock(&m_mutex);
    if (!fullFrame.isNull()) {
        m_latestFrame = fullFrame; // already a deep copy
    }
    if (cursorValid) {
        m_cursorPhysical = cursorPhysical;
        m_haveCursor = true;
    }
}

void PipeWireCaptureManager::publishStreamName(const QString &name)
{
    QMutexLocker lock(&m_mutex);
    m_streamName = name;
}

void PipeWireCaptureManager::publishStreamError(const QString &details)
{
    QMetaObject::invokeMethod(this, [this, details] {
        fail(details.isEmpty()
            ? i18n("Screen sharing has stopped. Restart KMag to share the screen again.")
            : i18n("Screen sharing has stopped: %1. Restart KMag to share the screen again.", details));
    }, Qt::QueuedConnection);
}

void PipeWireCaptureManager::fail(const QString &message)
{
    if (m_failed) {
        return;
    }
    m_failed = true;
    // Without a stream there are no frames, so the view goes blank instead of showing
    // an outdated picture.
    stop();
    Q_EMIT captureError(message);
}

bool PipeWireCaptureManager::locateOutput(const QSize &frameSize)
{
    const QList<QScreen *> screens = QGuiApplication::screens();
    const auto find = [&](auto matches) {
        const auto it = std::find_if(screens.begin(), screens.end(), matches);
        m_output = it != screens.end() ? *it : nullptr;
        return !m_output.isNull();
    };

    // Sizes may differ by the rounding of a fractional scale.
    const auto same = [](const QSize &a, const QSize &b) {
        return qAbs(a.width() - b.width()) <= 2 && qAbs(a.height() - b.height()) <= 2;
    };

    // Usually the portal tells where the monitor is.
    if (m_position && find([&](QScreen *s) { return s->geometry().topLeft() == *m_position; })) {
        return true;
    }
    // Before Plasma 6.6 it doesn't, but KWin names the stream after the monitor.
    QMutexLocker lock(&m_mutex);
    const QString streamName = m_streamName;
    lock.unlock();
    if (find([&](QScreen *s) { return streamName == QLatin1String("kwin-screencast-") + s->name(); })) {
        return true;
    }
    // Otherwise go by the size, in physical pixels if there is only that of the picture.
    // This cannot tell equal monitors apart.
    if (find([&](QScreen *s) {
            return m_size.isValid() ? same(s->size(), m_size)
                                    : same((QSizeF(s->size()) * s->devicePixelRatio()).toSize(), frameSize);
        })) {
        return true;
    }
    // Plasma also offers to share the whole desktop or a region, although only a monitor
    // was asked for, and gives neither a position. The desktop stays the same area, even
    // if a monitor joins or leaves.
    const QRect desktop = screens.isEmpty() ? QRect() : screens.first()->virtualGeometry();
    if (m_size.isValid() && same(m_size, desktop.size())) {
        m_desktop = desktop;
        return true;
    }
    return false;
}

QRect PipeWireCaptureManager::outputGeometry() const
{
    return m_output ? m_output->geometry() : m_desktop;
}

QImage PipeWireCaptureManager::getFrame(const QRect &globalRegion)
{
    QMutexLocker lock(&m_mutex);
    const QImage frame = m_latestFrame;
    lock.unlock();
    if (frame.isNull()) {
        return QImage();
    }
    if (!m_located && !locateOutput(frame.size())) {
        writeRestoreToken(QString()); // ask again next time
        fail(i18n("KMag can only magnify a whole screen. Restart KMag and share a screen "
                  "instead of a part of it."));
        return QImage();
    }
    m_located = true;
    // Scale-aware crop: maps the logical region to physical pixels and tags the
    // result with the output's device-pixel-ratio (grabWindow parity).
    return KMagCapture::cropGlobalRegion(frame, outputGeometry(), globalRegion);
}

QPoint PipeWireCaptureManager::getCursorPosition() const
{
    QMutexLocker lock(&m_mutex);
    const QSize frameSize = m_latestFrame.size();
    const QPoint position = m_cursorPhysical;
    const bool known = m_haveCursor;
    lock.unlock();

    // No position yet: fall back to QCursor::pos(). It is stale on Wayland but
    // harmless until the first frame arrives.
    const QRect output = known && !frameSize.isEmpty() ? outputGeometry() : QRect();
    if (output.isEmpty()) {
        return ScreenCaptureManager::getCursorPosition();
    }
    // Map physical stream pixels to global logical coordinates with the same scale
    // as cropGlobalRegion().
    return output.topLeft()
        + QPoint(qRound(position.x() * qreal(output.width()) / frameSize.width()),
                 qRound(position.y() * qreal(output.height()) / frameSize.height()));
}

// ---- PipeWire setup --------------------------------------------------------------

bool PipeWireCaptureManager::startPipeWire(int fd, std::uint32_t nodeId)
{
    if (fd < 0) {
        return false;
    }
    // pw_context_connect_fd() takes ownership of `fd` only on success. On any
    // failure before/at that call, we must close `fd` ourselves.
    pw_init(nullptr, nullptr);
    d->loop = pw_thread_loop_new("kmag-pw", nullptr);
    if (!d->loop) {
        ::close(fd);
        return false;
    }
    d->ctx = pw_context_new(pw_thread_loop_get_loop(d->loop), nullptr, 0);
    if (!d->ctx) {
        ::close(fd);
        return false;
    }
    if (pw_thread_loop_start(d->loop) < 0) {
        ::close(fd);
        return false;
    }

    // The callbacks get `d`, which outlives them: stop() joins the PipeWire thread.
    d->nodeId = nodeId;
    pw_thread_loop_lock(d->loop);
    d->core = pw_context_connect_fd(d->ctx, fd, nullptr, 0); // takes fd ownership on success
    if (!d->core) {
        pw_thread_loop_unlock(d->loop);
        ::close(fd); // connect_fd failed -> ownership did not transfer
        return false;
    }

    d->registry = pw_core_get_registry(d->core, PW_VERSION_REGISTRY, 0);
    if (d->registry) {
        pw_registry_add_listener(d->registry, &d->registryHook, &kRegistryEvents, d);
        d->node = static_cast<pw_proxy *>(pw_registry_bind(d->registry, nodeId, PW_TYPE_INTERFACE_Node,
                                                           PW_VERSION_NODE, 0));
    }
    if (d->node) {
        pw_node_add_listener(reinterpret_cast<pw_node *>(d->node), &d->nodeHook, &kNodeEvents, d);
    }

    d->stream = pw_stream_new(d->core, "kmag-capture",
        pw_properties_new(PW_KEY_MEDIA_TYPE, "Video",
                          PW_KEY_MEDIA_CATEGORY, "Capture",
                          PW_KEY_MEDIA_ROLE, "Screen", nullptr));
    if (!d->stream) {
        pw_thread_loop_unlock(d->loop);
        return false; // connect_fd already owns fd; teardown is left to stop()/dtor
    }
    pw_stream_add_listener(d->stream, &d->streamHook, &kStreamEvents, d);

    std::uint8_t b[2048];
    struct spa_pod_builder pb = SPA_POD_BUILDER_INIT(b, sizeof(b));
    struct spa_rectangle defSize { 1920, 1080 };
    struct spa_rectangle minSize { 1, 1 };
    struct spa_rectangle maxSize { 8192, 8192 };
    struct spa_fraction defRate { 30, 1 };
    struct spa_fraction minRate { 0, 1 };
    struct spa_fraction maxRate { 360, 1 };
    const struct spa_pod *params[2];
    params[0] = static_cast<const struct spa_pod *>(spa_pod_builder_add_object(&pb,
        SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat,
        SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
        SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
        SPA_FORMAT_VIDEO_format,
        SPA_POD_CHOICE_ENUM_Id(4, SPA_VIDEO_FORMAT_BGRA, SPA_VIDEO_FORMAT_BGRA,
                               SPA_VIDEO_FORMAT_RGBA, SPA_VIDEO_FORMAT_BGRx),
        SPA_FORMAT_VIDEO_size,
        SPA_POD_CHOICE_RANGE_Rectangle(&defSize, &minSize, &maxSize),
        SPA_FORMAT_VIDEO_framerate,
        SPA_POD_CHOICE_RANGE_Fraction(&defRate, &minRate, &maxRate)));
    // Request per-frame cursor-position metadata (cursor_mode = METADATA): the
    // Wayland-safe global pointer source for follow-mouse. See getCursorPosition().
    params[1] = static_cast<const struct spa_pod *>(spa_pod_builder_add_object(&pb,
        SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta,
        SPA_PARAM_META_type, SPA_POD_Id(SPA_META_Cursor),
        SPA_PARAM_META_size,
        SPA_POD_CHOICE_RANGE_Int(KMAG_CURSOR_META_SIZE(64, 64),
                                 KMAG_CURSOR_META_SIZE(1, 1),
                                 KMAG_CURSOR_META_SIZE(256, 256))));

    const int r = pw_stream_connect(d->stream, PW_DIRECTION_INPUT, nodeId,
        static_cast<enum pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT
                                          | PW_STREAM_FLAG_MAP_BUFFERS),
        params, 2);
    pw_thread_loop_unlock(d->loop);
    return r >= 0;
}

QString PipeWireCaptureManager::readRestoreToken() const
{
    KConfigGroup cg(KSharedConfig::openConfig(), QStringLiteral("ScreenCapture"));
    return cg.readEntry("RestoreToken", QString());
}

void PipeWireCaptureManager::writeRestoreToken(const QString &token)
{
    KConfigGroup cg(KSharedConfig::openConfig(), QStringLiteral("ScreenCapture"));
    if (token.isEmpty()) {
        cg.deleteEntry("RestoreToken");
    } else {
        cg.writeEntry("RestoreToken", token);
    }
    cg.sync();
}

#include "pipewirecapturemanager.moc"
