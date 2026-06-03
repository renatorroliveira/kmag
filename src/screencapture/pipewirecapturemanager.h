// SPDX-FileCopyrightText: 2026 Renato Oliveira <renatorroliveira@gmail.com>
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef PIPEWIRECAPTUREMANAGER_H
#define PIPEWIRECAPTUREMANAGER_H

#include "screencapturemanager.h"

#include <QImage>
#include <QMutex>
#include <QPoint>
#include <QPointer>
#include <QRect>
#include <QScreen>
#include <QSize>
#include <cstdint>
#include <optional>

// Opaque, file-scope private state (hides all pipewire/spa C types). Defined in
// the .cpp at file scope so file-local callbacks can name it without poking at a
// private nested type.
struct PipeWireBackendPrivate;
class PortalSession;

/// Capture via the XDG Desktop Portal ScreenCast interface + PipeWire.
///
/// A single monitor, picked by the user, is streamed. getFrame() crops the
/// requested global region out of that monitor's latest frame.
class PipeWireCaptureManager : public ScreenCaptureManager
{
    Q_OBJECT
public:
    explicit PipeWireCaptureManager(QObject *parent = nullptr);
    ~PipeWireCaptureManager() override;

    void start() override;
    void stop() override;
    QImage getFrame(const QRect &globalRegion) override;
    QString backendName() const override;

    // Wayland global pointer position, derived from the stream's per-frame
    // cursor metadata (physical stream pixels -> global logical coords). Falls
    // back to the base QCursor::pos() until a frame with valid cursor metadata
    // has arrived.
    QPoint getCursorPosition() const override;

    // Called from the PipeWire thread for every buffer. @p fullFrame is null if it
    // has no new picture. @p cursorPhysical is in physical stream pixels and only
    // meaningful if @p cursorValid.
    void publishFrame(const QImage &fullFrame, const QPoint &cursorPhysical, bool cursorValid);
    // Called from the PipeWire thread, before the first frame.
    void publishStreamName(const QString &name);
    // Called from any thread when there won't be any more frames.
    void publishStreamError(const QString &details);

private:
    PipeWireBackendPrivate *d = nullptr;

    bool startPipeWire(int fd, std::uint32_t nodeId);

    QString readRestoreToken() const;
    void writeRestoreToken(const QString &token);

    // GUI thread only. locateOutput() finds out which monitor is streamed and returns
    // false if it is none. outputGeometry() is in global logical coordinates, empty
    // before that or if the monitor is gone.
    bool locateOutput(const QSize &frameSize);
    QRect outputGeometry() const;
    void fail(const QString &message);

    PortalSession *m_session = nullptr;
    std::optional<QPoint> m_position; // of what is streamed, from the portal
    QSize m_size; // likewise, in logical pixels
    QPointer<QScreen> m_output; // the streamed monitor ...
    QRect m_desktop; // ... or the area of the whole desktop
    bool m_located = false;
    bool m_failed = false;

    // written by the PipeWire thread, read by the GUI thread
    mutable QMutex m_mutex;
    QImage m_latestFrame; // the whole monitor, deep-copied
    QString m_streamName;
    QPoint m_cursorPhysical; // in physical stream pixels
    bool m_haveCursor = false;
};

#endif // PIPEWIRECAPTUREMANAGER_H
