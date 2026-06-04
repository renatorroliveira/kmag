// SPDX-FileCopyrightText: 2026 Renato Oliveira <renatorroliveira@gmail.com>
// SPDX-License-Identifier: GPL-2.0-or-later
#ifndef KMAG_DOCKCONTROLLER_H
#define KMAG_DOCKCONTROLLER_H

#include "dockingmanager.h"
#include <QObject>
#include <QPointer>
#include <QRect>
#include <memory>

class QMainWindow;
class QScreen;
class QWidget;
class KMagZoomView;
class DockControlPanel;

// Callbacks the controller uses to keep host UI (menu actions, dock toggle) in
// sync and to reach the host's XmlGui context menu. KmagApp implements this.
class IDockHost
{
public:
    virtual ~IDockHost() = default;
    virtual QMainWindow *dockMainWindow() = 0;
    virtual void setDockToggleChecked(bool checked) = 0;   // sync m_dockMode (no signal)
    virtual void setDockEdgeChecked(DockingManager::Edge e) = 0; // sync edge group (no signal)
    virtual void setDockEdgeActionsEnabled(bool enabled) = 0;
    virtual bool activeModeFitsToWindow() const = 0;
    virtual void popupDockContextMenu(QWidget *strip, const QPoint &globalPos) = 0;
    virtual void addStripActions(QWidget *strip) = 0;
    virtual void removeStripActions(QWidget *strip) = 0;
};

// Orchestrates docking: reparents the zoom view out to a frameless top-level,
// swaps a DockControlPanel into the main window, drives the backend and reacts
// to screen changes.
class DockController : public QObject
{
    Q_OBJECT
public:
    using Edge = DockingManager::Edge;

    DockController(IDockHost *host, KMagZoomView *view, QObject *parent = nullptr);
    ~DockController() override;

    bool isAvailable() const { return m_backend != nullptr; }
    bool isDocked() const { return m_docked; }
    Edge edge() const { return m_edge; }
    int thickness() const { return m_thickness; }

    // Apply persisted config before any docking.
    void configure(Edge edge, int thickness, const QString &screenName);
    // Name of the monitor the strip belongs on, even while that is disconnected.
    QString screenName() const { return m_screenName; }
    // The selection as it would be without docking.
    QRect undockedSelection() const;

    void enterDock();   // rolls back + leaves m_dockMode unchecked on failure
    void exitDock();
    void setEdge(Edge edge);        // live
    void setThickness(int thickness); // live

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    QScreen *resolveScreen() const;        // saved name, else primary
    void setScreen(QScreen *screen);
    void updateLayout();                   // apply edge, thickness and work area
    void onScreenRemoved(QScreen *screen);
    void onScreenAdded(QScreen *screen);
    void onStrutChanged();
    void onDesktopChanged();
    void restoreMode();                    // what docking changed about it
    void rollbackFailedDock();

    IDockHost *m_host;
    QPointer<KMagZoomView> m_view;
    QPointer<DockControlPanel> m_panel;
    std::unique_ptr<DockingManager> m_backend;

    bool m_docked = false;
    Edge m_edge = Edge::Top;
    int m_thickness = 300;
    QPointer<QScreen> m_screen;
    QString m_screenName;       // persisted preference ("" => primary)
    bool m_interiorEdgeWarned = false;
    QRect m_workArea;           // that the layout was made for
    QRect m_selection;          // before docking
    QPoint m_selectionCenter;   // before docking, without the view's refit shift
};

#endif // KMAG_DOCKCONTROLLER_H
