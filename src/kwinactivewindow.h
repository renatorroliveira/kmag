// SPDX-FileCopyrightText: 2026 Renato Oliveira <renatorroliveira@gmail.com>
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef KWINACTIVEWINDOW_H
#define KWINACTIVEWINDOW_H

#include <QList>
#include <QObject>
#include <QRect>
#include <QString>
#include <QTemporaryFile>

/// Where the active window is on Wayland, which only the compositor knows.
///
/// Loads a script into KWin that reports the active window over D-Bus, and
/// removes it again when destroyed. With other compositors nothing is known.
class KWinActiveWindow : public QObject
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.kde.kmag.ActiveWindow")

public:
    explicit KWinActiveWindow(QObject *parent = nullptr);
    ~KWinActiveWindow() override;

    /// Converts a position in the active window to one on the desktop. Returns
    /// the same position if the window is not known.
    QPoint toDesktop(const QPoint &pos) const { return m_surface.topLeft() + pos; }

    /// Identifies the window
    QString id() const { return m_id; }

    /// The process that the window belongs to
    uint pid() const { return m_pid; }

    /// Whether another window belongs to this process, but not the active one.
    /// The process that sandboxed applications use for D-Bus has no window.
    bool isInactive(uint pid) const { return pid != m_pid && m_pids.contains(pid); }

    /// How many physical pixels a logical one has where the window is
    qreal scale() const { return m_scale; }

    /// The size of the shadow at the left and at the top, if the application
    /// draws it. toDesktop() counts it as a part of the window.
    QPoint shadow() const { return m_shadow; }

    /// Where the monitor with the window is on the desktop
    QPoint monitor() const { return m_monitor; }

public Q_SLOTS:
    /// Called by the script with numbers that are separated by spaces, see there,
    /// or with nothing if no window is active
    Q_SCRIPTABLE void update(const QString &window);

Q_SIGNALS:
    void changed();

private:
    void load();

    QString m_name;
    QString m_path;
    QTemporaryFile m_script;
    int m_attempts = 0;

    QString m_id;
    uint m_pid = 0;
    QList<uint> m_pids; // of all windows
    QRect m_surface; // including the shadow
    QPoint m_shadow;
    QPoint m_monitor;
    qreal m_scale = 1;
};

#endif // KWINACTIVEWINDOW_H
