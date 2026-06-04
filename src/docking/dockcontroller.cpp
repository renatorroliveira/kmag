// SPDX-FileCopyrightText: 2026 Renato Oliveira <renatorroliveira@gmail.com>
// SPDX-License-Identifier: GPL-2.0-or-later
#include "dockcontroller.h"

#include "dockcontrolpanel.h"
#include "kmagzoomview.h"

#include <KLocalizedString>
#include <KMessageBox>
#include <KWindowSystem>
#include <KX11Extras>

#include <QContextMenuEvent>
#include <QEvent>
#include <QGuiApplication>
#include <QMainWindow>
#include <QScreen>
#include <QWindow>

DockController::DockController(IDockHost *host, KMagZoomView *view, QObject *parent)
    : QObject(parent)
    , m_host(host)
    , m_view(view)
    , m_backend(DockingManager::create())
{
    connect(qApp, &QGuiApplication::screenRemoved, this, &DockController::onScreenRemoved);
    connect(qApp, &QGuiApplication::screenAdded, this, &DockController::onScreenAdded);
    if (KWindowSystem::isPlatformX11()) {
        connect(KX11Extras::self(), &KX11Extras::strutChanged, this, &DockController::onStrutChanged);
        // strutChanged() can miss that a window with a strut was closed
        connect(KX11Extras::self(), &KX11Extras::windowRemoved, this, &DockController::onStrutChanged);
    }
}

DockController::~DockController() = default;

void DockController::configure(Edge edge, int thickness, const QString &screenName)
{
    m_edge = edge;
    m_thickness = qMax(thickness, KMagDock::MinThickness);
    m_screenName = screenName;
}

QRect DockController::undockedSelection() const
{
    if (!m_docked || !m_view) {
        return m_view ? m_view->getSelRectPos() : QRect();
    }
    // Docking resized the selection and may have pushed it to fit on the desktop. Undo
    // that, unless the user has moved it since.
    QRect selection = m_selection;
    const QPoint center = m_view->getSelRectPos().center();
    if (center - m_view->getRefitShift() != m_selectionCenter) {
        selection.moveCenter(center);
    }
    // its monitor may be gone
    const QRect desktop = m_view->screen()->virtualGeometry();
    selection.moveRight(qMin(selection.right(), desktop.right()));
    selection.moveBottom(qMin(selection.bottom(), desktop.bottom()));
    selection.moveLeft(qMax(selection.left(), desktop.left()));
    selection.moveTop(qMax(selection.top(), desktop.top()));
    return selection;
}

QScreen *DockController::resolveScreen() const
{
    if (!m_screenName.isEmpty()) {
        const auto screens = QGuiApplication::screens();
        for (QScreen *s : screens) {
            if (s->name() == m_screenName) {
                return s;
            }
        }
    }
    return QGuiApplication::primaryScreen();
}

void DockController::setScreen(QScreen *screen)
{
    if (m_screen) {
        m_screen->disconnect(this);
    }
    m_screen = screen;
    connect(screen, &QScreen::geometryChanged, this, &DockController::updateLayout);
    // the reserved space is relative to the whole desktop
    connect(screen, &QScreen::virtualGeometryChanged, this, &DockController::updateLayout);
}

void DockController::updateLayout()
{
    if (!m_screen || !m_view) {
        return;
    }
    m_workArea = m_backend->workArea(m_screen);
    const int maximum = KMagDock::maxThickness(m_workArea, m_edge);
    const int thickness = qMin(m_thickness, maximum);
    m_view->setGeometry(KMagDock::stripRect(m_workArea, m_edge, thickness));
    m_backend->updateDock(m_edge, thickness, m_screen, m_workArea);
    if (m_panel) {
        m_panel->setState(m_edge, thickness, maximum);
    }
    // Wayland applies some of this with the next frame, which may be long in coming if
    // refreshing has been stopped.
    m_view->viewport()->update();
}

void DockController::enterDock()
{
    if (!m_backend || m_docked || !m_view) {
        return;
    }
    QScreen *screen = resolveScreen();
    if (!screen) {
        return;
    }
    if (m_screenName.isEmpty()) {
        m_screenName = screen->name();
    }

    m_selection = m_view->getSelRectPos();
    m_selectionCenter = m_selection.center() - m_view->getRefitShift();
    setScreen(screen);

    // The strip is always filled; undocking goes back to what the mode needs. The frame
    // of the selection is drawn in the main window and would cover the control panel.
    m_view->setFitToWindow(true);
    m_view->showSelRect(false);

    // Swap the view out for the control panel.
    QMainWindow *mw = m_host->dockMainWindow();
    mw->takeCentralWidget(); // detaches m_view without deleting it
    m_panel = new DockControlPanel(mw);
    mw->setCentralWidget(m_panel);
    connect(m_panel, &DockControlPanel::edgeChangeRequested, this, &DockController::setEdge);
    connect(m_panel, &DockControlPanel::thicknessChangeRequested, this, &DockController::setThickness);
    connect(m_panel, &DockControlPanel::undockRequested, this, [this] { m_host->setDockToggleChecked(false); exitDock(); });

    // Reparent the view to a frameless top-level and realize its native surface.
    m_view->setParent(nullptr, Qt::Window | Qt::FramelessWindowHint);
    m_view->createWinId();
    if (!m_backend->dock(m_view->windowHandle(), m_screen)) {
        rollbackFailedDock();
        return;
    }
    updateLayout();

    // Right-click on the strip routes to the host's XmlGui context menu.
    // QAbstractScrollArea forwards the viewport's context-menu event up to the
    // scroll-area widget, so an event filter on both is the reliable hook.
    m_view->installEventFilter(this);
    m_view->viewport()->installEventFilter(this);

    m_view->show();
    m_host->addStripActions(m_view);
    m_host->setDockEdgeChecked(m_edge);
    m_host->setDockEdgeActionsEnabled(true);
    m_docked = true;

    // Last, because a monitor may go or the user may quit while this is open.
    if (!m_interiorEdgeWarned && !m_backend->canReserve(m_screen, m_edge)) {
        m_interiorEdgeWarned = true;
        KMessageBox::information(m_host->dockMainWindow(),
            i18n("This screen edge is on the interior of a multi-monitor desktop. "
                 "The window manager may not reserve space there, so other windows "
                 "might overlap the magnifier."),
            i18n("Docked Mode"),
            QStringLiteral("kmag_dock_interior_edge"));
    }
}

void DockController::rollbackFailedDock()
{
    m_view->removeEventFilter(this);
    if (m_view->viewport()) {
        m_view->viewport()->removeEventFilter(this);
    }
    m_host->removeStripActions(m_view);

    QMainWindow *mw = m_host->dockMainWindow();
    if (m_panel) {
        mw->takeCentralWidget();
        m_panel->deleteLater();
        m_panel.clear();
    }
    m_view->setParent(mw);
    mw->setCentralWidget(m_view);
    m_docked = false;
    m_view->setSelRectPos(m_selection);
    restoreMode();
    m_view->show();

    m_host->setDockToggleChecked(false);
    m_host->setDockEdgeActionsEnabled(false);

    KMessageBox::error(mw, i18n("Could not dock the magnifier to the screen edge."),
                       i18n("Docked Mode"));
}

void DockController::exitDock()
{
    if (!m_docked || !m_view) {
        return;
    }
    const QRect selection = undockedSelection();
    m_screen->disconnect(this);

    m_view->removeEventFilter(this);
    if (m_view->viewport()) {
        m_view->viewport()->removeEventFilter(this);
    }
    m_host->removeStripActions(m_view);

    if (m_backend) {
        m_backend->releaseDock();
    }

    QMainWindow *mw = m_host->dockMainWindow();
    if (m_panel) {
        mw->takeCentralWidget();
        m_panel->deleteLater();
        m_panel.clear();
    }

    // Reparent the view back into the main window. (Destroys the dock surface.)
    m_view->setParent(mw);
    mw->setCentralWidget(m_view);
    m_docked = false;
    m_view->setSelRectPos(selection);
    restoreMode();
    m_view->show();
    // the strip may have been all there was to see
    mw->setWindowState(mw->windowState() & ~Qt::WindowMinimized);

    m_host->setDockEdgeActionsEnabled(false);
}

void DockController::restoreMode()
{
    const bool fit = m_host->activeModeFitsToWindow();
    m_view->setFitToWindow(fit);
    m_view->showSelRect(!fit);
}

void DockController::setEdge(Edge edge)
{
    m_edge = edge;
    if (m_docked) {
        updateLayout();
        m_host->setDockEdgeChecked(m_edge);
    }
}

void DockController::setThickness(int thickness)
{
    m_thickness = qMax(thickness, KMagDock::MinThickness);
    if (m_docked) {
        updateLayout();
    }
}

bool DockController::eventFilter(QObject *watched, QEvent *event)
{
    if (m_docked && event->type() == QEvent::ContextMenu
        && (watched == m_view || watched == m_view->viewport())) {
        auto *cme = static_cast<QContextMenuEvent *>(event);
        m_host->popupDockContextMenu(m_view, cme->globalPos());
        cme->accept();
        return true;
    }
    if (m_docked && event->type() == QEvent::Close && watched == m_view) {
        // Closing the strip must behave like closing the app while docked:
        // route through the main window so queryClose() persists the docked
        // state (Docked=true) before teardown. Only refuse if that does: when the
        // application quits, Qt closes all windows and gives up at the first refusal.
        QMainWindow *mw = m_host->dockMainWindow();
        if (mw && mw->close()) {
            return QObject::eventFilter(watched, event);
        }
        event->ignore();
        return true;
    }
    return QObject::eventFilter(watched, event);
}

void DockController::onScreenRemoved(QScreen *screen)
{
    QScreen *fallback = QGuiApplication::primaryScreen();
    if (m_docked && screen == m_screen && fallback) { // none if KMag is shutting down
        setScreen(fallback);
        updateLayout();
    }
    onDesktopChanged();
}

void DockController::onScreenAdded(QScreen *screen)
{
    // the monitor that the strip belongs on is back
    if (m_docked && screen != m_screen && screen->name() == m_screenName) {
        setScreen(screen);
        updateLayout();
    }
    onDesktopChanged();
}

void DockController::onDesktopChanged()
{
    // The reserved space depends on the size of the desktop, even if nothing happens to
    // the monitor of the strip. Qt is still in the middle of the change here.
    QMetaObject::invokeMethod(this, [this] {
        if (m_docked) {
            updateLayout();
        }
    }, Qt::QueuedConnection);
}

void DockController::onStrutChanged()
{
    // Our own strip gets here as well, but doesn't change the work area.
    if (m_docked && m_screen && m_backend->workArea(m_screen) != m_workArea) {
        updateLayout();
    }
}
