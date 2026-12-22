// SPDX-FileCopyrightText: 2026 Renato Oliveira <renatorroliveira@gmail.com>
// SPDX-License-Identifier: GPL-2.0-or-later

#include "kwinactivewindow.h"

#include <QCoreApplication>
#include <QDBusConnection>
#include <QDBusError>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusServiceWatcher>
#include <QDir>
#include <QTimer>

// A string, because callDBus() picks a type for each number by its value.
static const char scriptSource[] = R"(
let current = null;
function report() {
    let text = "";
    if (current) {
        const surface = current.bufferGeometry;
        const client = current.clientGeometry;
        const output = current.output;
        text = [surface.x, surface.y, surface.width, surface.height,
                client.x - surface.x, client.y - surface.y,
                output.geometry.x, output.geometry.y, output.devicePixelRatio, current.internalId, current.pid,
                ...workspace.stackingOrder.map(window => window.pid)].join(" ");
    }
    callDBus("%1", "%2", "org.kde.kmag.ActiveWindow", "update", text);
}
function follow(window) {
    try {
        current.bufferGeometryChanged.disconnect(report);
    } catch (e) {
        // there was none, or it is gone
    }
    current = window;
    if (current) {
        current.bufferGeometryChanged.connect(report);
    }
    report();
}
workspace.windowActivated.connect(follow);
follow(workspace.activeWindow);
)";

static QDBusMessage scriptingCall(const QString &method, const QVariantList &args = {})
{
    QDBusMessage call = QDBusMessage::createMethodCall(QStringLiteral("org.kde.KWin"), QStringLiteral("/Scripting"),
                                                       QStringLiteral("org.kde.kwin.Scripting"), method);
    call.setAutoStartService(false);
    call.setArguments(args);
    return call;
}

KWinActiveWindow::KWinActiveWindow(QObject *parent)
    : QObject(parent)
    , m_script(QDir::tempPath() + QStringLiteral("/kmag-XXXXXX.js"))
{
    static int count = 0;
    ++count;
    m_name = QStringLiteral("kmag-%1-%2").arg(QCoreApplication::applicationPid()).arg(count);
    m_path = QStringLiteral("/ActiveWindow/%1").arg(count);

    QDBusConnection bus = QDBusConnection::sessionBus();
    if (!m_script.open() || !bus.registerObject(m_path, this, QDBusConnection::ExportScriptableSlots)) {
        return;
    }
    m_script.write(QString::fromLatin1(scriptSource).arg(bus.baseService(), m_path).toUtf8());
    m_script.close();
    load();
    // KWin may be started again after a crash.
    auto *watcher = new QDBusServiceWatcher(QStringLiteral("org.kde.KWin"), bus, QDBusServiceWatcher::WatchForRegistration, this);
    connect(watcher, &QDBusServiceWatcher::serviceRegistered, this, &KWinActiveWindow::load);
}

void KWinActiveWindow::load()
{
    auto *loading = new QDBusPendingCallWatcher(
        QDBusConnection::sessionBus().asyncCall(scriptingCall(QStringLiteral("loadScript"), {m_script.fileName(), m_name})), this);
    connect(loading, &QDBusPendingCallWatcher::finished, this, [this, loading] {
        loading->deleteLater();
        if (loading->isError()) {
            // While KWin starts, it has its name before it can load scripts.
            if (loading->error().type() == QDBusError::UnknownObject && m_attempts++ < 20) {
                QTimer::singleShot(500, this, &KWinActiveWindow::load);
            }
        } else {
            m_attempts = 0;
            // Runs all scripts that are not running yet. The returned ID may
            // belong to another script, too (bug 530627).
            QDBusConnection::sessionBus().send(scriptingCall(QStringLiteral("start")));
        }
    });
}

KWinActiveWindow::~KWinActiveWindow()
{
    QDBusConnection::sessionBus().unregisterObject(m_path);
    QDBusConnection::sessionBus().send(scriptingCall(QStringLiteral("unloadScript"), {m_name}));
}

void KWinActiveWindow::update(const QString &window)
{
    const QStringList parts = window.split(QLatin1Char(' '));
    const auto number = [&parts](int i) {
        return qRound(parts.value(i).toDouble());
    };
    m_surface = QRect(number(0), number(1), number(2), number(3));
    m_shadow = QPoint(number(4), number(5));
    m_monitor = QPoint(number(6), number(7));
    m_scale = parts.size() > 8 ? parts.at(8).toDouble() : 1;
    m_id = parts.value(9);
    m_pid = parts.value(10).toUInt();
    m_pids.clear();
    for (const QString &pid : parts.mid(11)) {
        m_pids << pid.toUInt();
    }
    Q_EMIT changed();
}
