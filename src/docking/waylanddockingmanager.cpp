// SPDX-FileCopyrightText: 2026 Renato Oliveira <renatorroliveira@gmail.com>
// SPDX-License-Identifier: GPL-2.0-or-later
#include "waylanddockingmanager.h"

#if HAVE_LAYERSHELLQT

#include <LayerShellQt/Window>
#include <QScreen>

using LSWindow = LayerShellQt::Window;

QRect WaylandDockingManager::workArea(QScreen *screen) const
{
    // The compositor knows about panels and places the strip next to them. It has made
    // the strip shorter if there is one at its end, so stick to that length.
    QRect area = screen->geometry();
    if (m_window && m_window->isVisible() && screen == m_screen) {
        if (m_edge == Edge::Top || m_edge == Edge::Bottom) {
            area.setWidth(m_window->width());
        } else {
            area.setHeight(m_window->height());
        }
    }
    return area;
}

bool WaylandDockingManager::dock(QWindow *win, QScreen *screen)
{
    m_layer = win && screen ? LSWindow::get(win) : nullptr;
    if (!m_layer) {
        return false;
    }
    m_window = win;
    m_screen = screen;

    win->setScreen(screen);
    m_layer->setLayer(LSWindow::LayerTop);
    m_layer->setScope(QStringLiteral("dock"));
    m_layer->setKeyboardInteractivity(LSWindow::KeyboardInteractivityOnDemand);
    // The compositor dismisses the strip when its monitor goes away. Don't close it
    // (and KMag) then; the controller moves it to another monitor.
    m_layer->setCloseOnDismissed(false);
    return true;
}

void WaylandDockingManager::updateDock(Edge edge, int thickness, QScreen *screen, const QRect &)
{
    if (!m_layer || !m_window) {
        return;
    }
    if (screen == m_screen) { // QWindow::screen() has already followed the new geometry
        applyAnchors(edge, thickness);
        return;
    }
    // A layer surface belongs to one monitor for good. Showing the window again
    // creates a new one.
    m_screen = screen;
    const bool visible = m_window->isVisible();
    m_window->setVisible(false);
    m_window->setScreen(screen);
    applyAnchors(edge, thickness);
    m_window->setVisible(visible);
}

void WaylandDockingManager::applyAnchors(Edge edge, int thickness)
{
    m_edge = edge;
    LSWindow::Anchors anchors;
    LSWindow::Anchor exclusiveEdge = LSWindow::AnchorTop;
    switch (edge) {
    case Edge::Top:
        anchors = LSWindow::Anchors(LSWindow::AnchorTop | LSWindow::AnchorLeft | LSWindow::AnchorRight);
        exclusiveEdge = LSWindow::AnchorTop;
        break;
    case Edge::Bottom:
        anchors = LSWindow::Anchors(LSWindow::AnchorBottom | LSWindow::AnchorLeft | LSWindow::AnchorRight);
        exclusiveEdge = LSWindow::AnchorBottom;
        break;
    case Edge::Left:
        anchors = LSWindow::Anchors(LSWindow::AnchorLeft | LSWindow::AnchorTop | LSWindow::AnchorBottom);
        exclusiveEdge = LSWindow::AnchorLeft;
        break;
    case Edge::Right:
        anchors = LSWindow::Anchors(LSWindow::AnchorRight | LSWindow::AnchorTop | LSWindow::AnchorBottom);
        exclusiveEdge = LSWindow::AnchorRight;
        break;
    }
    m_layer->setAnchors(anchors);
    m_layer->setExclusiveEdge(exclusiveEdge);
    m_layer->setExclusiveZone(thickness);
}

void WaylandDockingManager::releaseDock()
{
    // The controller hides + destroys the surface on undock; nothing to release
    // at the protocol level here.
    m_layer = nullptr;
    m_window.clear();
}

#endif // HAVE_LAYERSHELLQT
