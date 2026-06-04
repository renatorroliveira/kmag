// SPDX-FileCopyrightText: 2026 Renato Oliveira <renatorroliveira@gmail.com>
// SPDX-License-Identifier: GPL-2.0-or-later
#include "x11dockingmanager.h"

#include <KWindowInfo>
#include <KX11Extras>
#include <netwm_def.h>

#include <QGuiApplication>
#include <QScreen>
#include <QtMath>

namespace {
constexpr NET::States kDockStates =
    NET::States(NET::SkipTaskbar | NET::SkipPager | NET::SkipSwitcher | NET::Sticky | NET::KeepAbove);

// X11 has physical pixels throughout. Qt scales the size of a screen and what is on
// it, but not the position of the screen.
QRect toPhysical(const QRect &r, const QScreen *screen)
{
    const QPoint origin = screen->geometry().topLeft();
    const qreal dpr = screen->devicePixelRatio();
    const QRect local = r.translated(-origin);
    const QPoint topLeft(qRound(local.x() * dpr), qRound(local.y() * dpr));
    const QPoint end(qRound((local.x() + local.width()) * dpr), qRound((local.y() + local.height()) * dpr));
    return QRect(topLeft, end - QPoint(1, 1)).translated(origin);
}

QRect fromPhysical(const QRect &r, const QScreen *screen)
{
    const QPoint origin = screen->geometry().topLeft();
    const qreal dpr = screen->devicePixelRatio();
    const QRect local = r.translated(-origin);
    const QPoint topLeft(qCeil(local.x() / dpr), qCeil(local.y() / dpr));
    const QPoint end(qFloor((local.x() + local.width()) / dpr), qFloor((local.y() + local.height()) / dpr));
    return QRect(topLeft, end - QPoint(1, 1)).translated(origin);
}

QRect physicalDesktop(const QScreen *screen)
{
    QRect desktop;
    const QList<QScreen *> screens = screen->virtualSiblings();
    for (const QScreen *s : screens) {
        desktop |= toPhysical(s->geometry(), s);
    }
    return desktop;
}
}

QRect X11DockingManager::workArea(QScreen *screen) const
{
    // QScreen::availableGeometry() ignores panels if there are several screens, and
    // otherwise counts our own strip as well.
    const WId ownWid = m_window ? m_window->winId() : 0;
    const QByteArray ownClass = KWindowInfo(ownWid, {}, NET::WM2WindowClass).windowClassClass();
    QList<KMagDock::Strut> struts;
    const QList<WId> windows = KX11Extras::windows();
    for (WId wid : windows) {
        if (wid == ownWid) {
            continue;
        }
        const KWindowInfo info(wid, {}, NET::WM2ExtendedStrut | NET::WM2WindowClass);
        if (wid > ownWid && info.windowClassClass() == ownClass) {
            // The strip of another KMag window, which makes room for ours. If we did
            // the same, neither would ever come to rest. It may belong to another
            // process, and the window ID is something that both agree on.
            continue;
        }
        const NETExtendedStrut s = info.extendedStrut();
        struts.append(KMagDock::Strut{{s.left_width, s.left_start, s.left_end,
                                       s.right_width, s.right_start, s.right_end,
                                       s.top_width, s.top_start, s.top_end,
                                       s.bottom_width, s.bottom_start, s.bottom_end}});
    }
    return fromPhysical(KMagDock::workArea(toPhysical(screen->geometry(), screen), physicalDesktop(screen), struts),
                        screen);
}

bool X11DockingManager::canReserve(QScreen *screen, Edge edge) const
{
    // KWin leaves struts between two monitors out of the work area of the desktop.
    return KMagDock::edgeIsOnOuterBorder(toPhysical(screen->geometry(), screen), physicalDesktop(screen), edge);
}

bool X11DockingManager::dock(QWindow *win, QScreen *screen)
{
    if (!win || !screen) {
        return false;
    }
    m_window = win;
    const WId wid = win->winId();
    KX11Extras::setType(wid, NET::Dock);
    KX11Extras::setState(wid, kDockStates);
    KX11Extras::setOnAllDesktops(wid, true);
    return true;
}

void X11DockingManager::updateDock(Edge edge, int thickness, QScreen *screen, const QRect &availGeom)
{
    if (!m_window || !screen) {
        return;
    }
    const KMagDock::Strut s = KMagDock::extendedStrut(toPhysical(screen->geometry(), screen),
                                                      toPhysical(availGeom, screen), physicalDesktop(screen),
                                                      edge, qRound(thickness * screen->devicePixelRatio()));
    // KX11Extras multiplies everything by this.
    const qreal dpr = qApp->devicePixelRatio();
    const auto up = [dpr](long value) { return qCeil(value / dpr); };
    const auto down = [dpr](long value) { return qFloor(value / dpr); };
    KX11Extras::setExtendedStrut(m_window->winId(),
        up(s.v[0]), up(s.v[1]), down(s.v[2]),
        up(s.v[3]), up(s.v[4]), down(s.v[5]),
        up(s.v[6]), up(s.v[7]), down(s.v[8]),
        up(s.v[9]), up(s.v[10]), down(s.v[11]));
}

void X11DockingManager::releaseDock()
{
    if (!m_window) {
        return;
    }
    const WId wid = m_window->winId();
    KX11Extras::setExtendedStrut(wid, 0,0,0, 0,0,0, 0,0,0, 0,0,0);
    KX11Extras::clearState(wid, kDockStates);
    KX11Extras::setType(wid, NET::Normal);
    KX11Extras::setOnAllDesktops(wid, false);
    m_window.clear();
}
