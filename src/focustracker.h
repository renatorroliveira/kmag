// SPDX-FileCopyrightText: 2026 Renato Oliveira <renatorroliveira@gmail.com>
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef FOCUSTRACKER_H
#define FOCUSTRACKER_H

#include <QHash>
#include <QList>
#include <QObject>
#include <QPoint>
#include <QString>
#include <QTimer>

#include <functional>
#include <memory>
#include <optional>

#include <qaccessibilityclient/registry.h>

class KWinActiveWindow;

/// Finds out where the keyboard focus is: the text cursor, or else the middle of
/// the focused widget.
///
/// Applications tell over D-Bus (AT-SPI) when the focus or a text cursor moves, and
/// are then asked where it is. They are never waited for, because one that hangs
/// would stop the magnifier, too. AccessibleObject::focusPoint() would wait.
class FocusTracker : public QObject
{
    Q_OBJECT

public:
    explicit FocusTracker(QObject *parent = nullptr);
    ~FocusTracker() override;

    void setActive(bool active);

Q_SIGNALS:
    /// The focus or the text cursor is now at this position on the desktop
    void moved(const QPoint &pos);
    /// Was made active, but the focus can't be found out in this session
    void unavailable();

private:
    struct Object {
        QString service;
        QString path;
        bool operator==(const Object &other) const { return service == other.service && path == other.path; }
        bool operator!=(const Object &other) const { return !(*this == other); }
    };
    /// What is asked about an object, and the replies
    struct Query;
    using QueryPtr = std::shared_ptr<Query>;
    struct Question;

    static Object toObject(const QAccessibleClient::AccessibleObject &object);
    void focusChanged(const Object &object);
    void caretMoved(const Object &object);

    /// Asks about an object, or once more if that is going on already
    void start(QueryPtr &query, const Object &object, bool isCertain = true);
    void askParents(const QueryPtr &query, const QString &path, int depth);
    void askForPosition(const QueryPtr &query);
    void ask(const QueryPtr &query, const QList<Question> &questions, const std::function<void()> &then);
    void askForCaret(const QueryPtr &query);
    void finish(const QueryPtr &query);

    bool hasFocus(const Query &query) const;
    std::optional<QPoint> position(const Query &query) const;
    QString windowId() const;
    void publish();

    static void enableAccessibility();
    void checkBus();

    QAccessibleClient::Registry m_registry;
    std::unique_ptr<KWinActiveWindow> m_window; // on Wayland
    bool m_active = false;

    std::optional<Object> m_focus;
    QueryPtr m_query; // about m_focus

    // Text cursors move in the background, too. Whether another object has the
    // focus is not known before it has answered, and must not delay m_query.
    QueryPtr m_otherQuery;
    QList<Object> m_others; // wait for m_otherQuery to finish
    QHash<QString, uint> m_pids; // by service, as far as known

    /// See finish(). Also if another window became active.
    QTimer m_checkAgain;

    int m_events = 0;
    int m_publishedEvent = 0;

    std::optional<QPoint> m_pos; // in its window on Wayland, otherwise on the desktop
    QString m_posWindow; // which one
    uint m_pid = 0; // and whose
};

#endif // FOCUSTRACKER_H
