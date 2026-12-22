// SPDX-FileCopyrightText: 2026 Renato Oliveira <renatorroliveira@gmail.com>
// SPDX-License-Identifier: GPL-2.0-or-later

#include "focustracker.h"
#include "kwinactivewindow.h"

#include <KWindowSystem>
#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusVariant>
#include <QFile>
#include <QGuiApplication>
#include <QUrl>
#include <cmath>
#include <qaccessibilityclient/accessibleobject.h>
#include <utility>

using QAccessibleClient::AccessibleObject;
using QAccessibleClient::Registry;

constexpr QLatin1StringView accessibleInterface("org.a11y.atspi.Accessible");
constexpr QLatin1StringView componentInterface("org.a11y.atspi.Component");
constexpr QLatin1StringView textInterface("org.a11y.atspi.Text");
constexpr QLatin1StringView propertiesInterface("org.freedesktop.DBus.Properties");

enum CoordinateType : uint { Screen, Window };

// from atspi-constants.h
enum Role : uint { CheckMenuItemRole = 8, MenuRole = 33, MenuItemRole = 35, PopupMenuRole = 41, RadioMenuItemRole = 45, TerminalRole = 60 };
enum State { ActiveState = 1, FocusedState = 12 };

struct FocusTracker::Query {
    Object object;
    int event; // number of the event that is the reason for it
    QString window; // that was active then
    bool repeat = false; // because of another event

    // Positions are relative to what the application believes to be the desktop.
    uint pid = 0;
    QString toolkit;
    int toolkitVersion = 0; // only the first number
    bool isCertain; // that it has the focus
    bool isFocused = false; // or a part of what is
    bool isInActiveWindow = false; // only known of web pages
    uint role = 0;
    bool isWebPage = false;
    bool isText = false;
    QRect widget;
    QRect widgetInWindow;
    int caret = 0;
    QRect atCaret[2]; // the character behind the text cursor, by CoordinateType
    QRect beforeCaret[2];
    bool isAfterNewline = false;
};

struct FocusTracker::Question {
    QString service;
    QString path;
    QString interface;
    QString method;
    QVariantList args;
    std::function<void(const QDBusMessage &reply)> use;
};

static QRect toRect(const QDBusMessage &reply)
{
    const QVariantList args = reply.arguments();
    if (reply.signature() == QLatin1String("(iiii)")) {
        return qdbus_cast<QRect>(args.at(0));
    }
    if (reply.signature() == QLatin1String("iiii")) {
        return QRect(args.at(0).toInt(), args.at(1).toInt(), args.at(2).toInt(), args.at(3).toInt());
    }
    return QRect();
}

// What applications report if they don't know
static bool isDefault(const QRect &rect)
{
    return rect == QRect(0, 0, 0, 0) || rect == QRect(-1, -1, -1, -1);
}

static QVariant toProperty(const QDBusMessage &reply)
{
    return reply.arguments().value(0).value<QDBusVariant>().variant();
}

static bool hasState(const QDBusMessage &reply, State state)
{
    return qdbus_cast<QList<uint>>(reply.arguments().value(0)).value(0) & (1u << state);
}

FocusTracker::FocusTracker(QObject *parent)
    : QObject(parent)
{
    connect(&m_registry, &Registry::focusChanged, this, [this](const AccessibleObject &object) {
        focusChanged(toObject(object));
    });
    connect(&m_registry, &Registry::textCaretMoved, this, [this](const AccessibleObject &object) {
        caretMoved(toObject(object));
    });
    m_checkAgain.setSingleShot(true);
    m_checkAgain.setInterval(200);
    connect(&m_checkAgain, &QTimer::timeout, this, [this] {
        if (m_focus) {
            start(m_query, *m_focus, m_posWindow == windowId());
        }
    });
}

FocusTracker::~FocusTracker() = default;

void FocusTracker::setActive(bool active)
{
    if (m_active == active) {
        return;
    }
    m_active = active;
    m_focus.reset();
    m_query.reset();
    m_otherQuery.reset();
    m_others.clear();
    m_checkAgain.stop();
    m_pos.reset();

    if (!active) {
        m_registry.subscribeEventListeners(Registry::NoEventListeners);
        m_window.reset();
        return;
    }
    m_registry.subscribeEventListeners(Registry::Focus | Registry::TextCaretMoved);
    enableAccessibility();
    checkBus();
    if (KWindowSystem::isPlatformWayland()) {
        m_window = std::make_unique<KWinActiveWindow>();
        connect(m_window.get(), &KWinActiveWindow::changed, this, [this] {
            if (m_posWindow == m_window->id()) {
                publish();
            } else if (m_focus && m_pid == m_window->pid()) {
                // Either the focus has changed before the window, or it will change
                // now. Give the application some time to notice.
                m_checkAgain.start();
            }
        });
    }
}

// Qt applications, for example, only report the focus if this is switched on. It
// stays on like after using a screen reader, which may depend on it by now.
void FocusTracker::enableAccessibility()
{
    const auto call = [](const QString &method, const QVariantList &value = {}) {
        QDBusMessage message = QDBusMessage::createMethodCall(QStringLiteral("org.a11y.Bus"), QStringLiteral("/org/a11y/bus"),
                                                              propertiesInterface, method);
        message.setArguments(QVariantList{QStringLiteral("org.a11y.Status"), QStringLiteral("IsEnabled")} + value);
        return message;
    };
    auto *watcher = new QDBusPendingCallWatcher(QDBusConnection::sessionBus().asyncCall(call(QStringLiteral("Get"))));
    connect(watcher, &QDBusPendingCallWatcher::finished, watcher, [watcher, call] {
        watcher->deleteLater();
        if (!watcher->isError() && !toProperty(watcher->reply()).toBool()) {
            QDBusConnection::sessionBus().send(
                call(QStringLiteral("Set"), {QVariant::fromValue(QDBusVariant(true))}));
        }
    });
}

// Without a working accessibility bus, applications can't report the focus.
void FocusTracker::checkBus()
{
    auto *watcher = new QDBusPendingCallWatcher(QDBusConnection::sessionBus().asyncCall(
        QDBusMessage::createMethodCall(QStringLiteral("org.a11y.Bus"), QStringLiteral("/org/a11y/bus"),
                                       QStringLiteral("org.a11y.Bus"), QStringLiteral("GetAddress"))), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, watcher] {
        watcher->deleteLater();
        // The bus doesn't notice if its socket gets deleted. Who is connected already
        // stays that, but applications that start later can't connect.
        const QString address = watcher->isError() ? QString() : watcher->reply().arguments().value(0).toString();
        const QLatin1StringView prefix("unix:path=");
        const QString socket = address.startsWith(prefix) ? address.mid(prefix.size()).section(QLatin1Char(','), 0, 0) : QString();
        const bool isSocketGone = !socket.isEmpty() && !QFile::exists(QUrl::fromPercentEncoding(socket.toUtf8()));
        const bool isBroken = address.isEmpty() || isSocketGone;
        // libqaccessibilityclient has asked the same before and connects when it is
        // told the answer, but that may be after us.
        QTimer::singleShot(500, this, [this, isBroken] {
            if (m_active && (isBroken || !QDBusConnection(QStringLiteral("a11y")).isConnected())) {
                Q_EMIT unavailable();
            }
        });
    });
}

FocusTracker::Object FocusTracker::toObject(const AccessibleObject &object)
{
    const QUrl url = object.url();
    return {url.fragment(), url.path()};
}

void FocusTracker::focusChanged(const Object &object)
{
    if (m_active) {
        if (m_focus != object) {
            m_pos.reset(); // belongs to the last one
            m_checkAgain.stop();
        }
        m_focus = object;
        start(m_query, object);
    }
}

void FocusTracker::caretMoved(const Object &object)
{
    if (!m_active) {
        return;
    }
    if (m_focus == object) {
        start(m_query, object);
    } else if (m_window && m_window->isInactive(m_pids.value(object.service))) {
        return;
    } else if (!m_otherQuery) {
        start(m_otherQuery, object, false);
    } else if (!m_others.contains(object)) {
        m_others << object; // nothing may push out another one
    }
}

void FocusTracker::start(QueryPtr &query, const Object &object, bool isCertain)
{
    ++m_events;
    if (query && query->object == object) {
        // Finish first. A slow application would never get to answer otherwise.
        query->repeat = true;
        query->isCertain = query->isCertain && isCertain;
        return;
    }
    query = std::make_shared<Query>();
    query->object = object;
    query->event = m_events;
    query->window = windowId();
    query->isCertain = isCertain;

    // plain pointers: the replies are only used as long as the query exists
    Query *const q = query.get();
    const auto &[service, path] = q->object;
    const QList<Question> questions{
        {QStringLiteral("org.freedesktop.DBus"), QStringLiteral("/org/freedesktop/DBus"), QStringLiteral("org.freedesktop.DBus"),
         QStringLiteral("GetConnectionUnixProcessID"), {service},
         [q](const QDBusMessage &reply) { q->pid = reply.arguments().value(0).toUInt(); }},
        {service, path, accessibleInterface, QStringLiteral("GetState"), {}, [q](const QDBusMessage &reply) {
             q->isFocused = hasState(reply, FocusedState);
         }},
        {service, path, accessibleInterface, QStringLiteral("GetAttributes"), {}, [q](const QDBusMessage &reply) {
             q->isWebPage = qdbus_cast<QMap<QString, QString>>(reply.arguments().value(0)).contains(QStringLiteral("tag"));
         }},
    };
    ask(query, questions, [this, query] {
        m_pids.insert(query->object.service, query->pid);
        if (hasFocus(*query)) {
            askForPosition(query);
        } else if (query->isWebPage && !(m_window && m_window->isInactive(query->pid))) {
            // The text cursor may be in a paragraph of a text that has the focus. In
            // Chromium that may also be in an inactive window.
            askParents(query, query->object.path, 0);
        } else {
            finish(query);
        }
    });
}

void FocusTracker::askParents(const QueryPtr &query, const QString &path, int depth)
{
    Query *const q = query.get();
    const auto parent = std::make_shared<Object>();
    ask(query, {{q->object.service, path, propertiesInterface, QStringLiteral("Get"), {accessibleInterface, QStringLiteral("Parent")},
                 [parent](const QDBusMessage &reply) {
                     const auto argument = toProperty(reply).value<QDBusArgument>();
                     if (argument.currentSignature() == QLatin1String("(so)")) {
                         QDBusObjectPath path;
                         argument.beginStructure();
                         argument >> parent->service >> path;
                         argument.endStructure();
                         parent->path = path.path();
                     }
                 }}}, [this, query, q, parent, depth] {
        if (parent->service != q->object.service || parent->path.endsWith(QLatin1String("/root")) || depth > 100) {
            finish(query);
            return;
        }
        ask(query, {{parent->service, parent->path, accessibleInterface, QStringLiteral("GetState"), {}, [q](const QDBusMessage &reply) {
                         q->isFocused = q->isFocused || hasState(reply, FocusedState);
                         q->isInActiveWindow = hasState(reply, ActiveState);
                     }}}, [this, query, parent, depth] {
            if (hasFocus(*query)) {
                askForPosition(query);
            } else {
                askParents(query, parent->path, depth + 1);
            }
        });
    });
}

void FocusTracker::askForPosition(const QueryPtr &query)
{
    Query *const q = query.get();
    const auto &[service, path] = q->object;
    const QList<Question> questions{
        {service, QStringLiteral("/org/a11y/atspi/accessible/root"), propertiesInterface, QStringLiteral("Get"),
         {QStringLiteral("org.a11y.atspi.Application"), QStringLiteral("ToolkitName")},
         [q](const QDBusMessage &reply) { q->toolkit = toProperty(reply).toString(); }},
        {service, QStringLiteral("/org/a11y/atspi/accessible/root"), propertiesInterface, QStringLiteral("Get"),
         {QStringLiteral("org.a11y.atspi.Application"), QStringLiteral("Version")},
         [q](const QDBusMessage &reply) {
             q->toolkitVersion = toProperty(reply).toString().section(QLatin1Char('.'), 0, 0).toInt();
         }},
        {service, path, accessibleInterface, QStringLiteral("GetRole"), {}, [q](const QDBusMessage &reply) {
             q->role = reply.arguments().value(0).toUInt();
         }},
        {service, path, accessibleInterface, QStringLiteral("GetInterfaces"), {}, [q](const QDBusMessage &reply) {
             q->isText = reply.arguments().value(0).toStringList().contains(textInterface);
         }},
        {service, path, componentInterface, QStringLiteral("GetExtents"), {Screen}, [q](const QDBusMessage &reply) {
             q->widget = toRect(reply);
         }},
        {service, path, componentInterface, QStringLiteral("GetExtents"), {Window}, [q](const QDBusMessage &reply) {
             q->widgetInWindow = toRect(reply);
         }},
        {service, path, propertiesInterface, QStringLiteral("Get"), {textInterface, QStringLiteral("CaretOffset")},
         [q](const QDBusMessage &reply) { q->caret = toProperty(reply).toInt(); }},
    };
    ask(query, questions, [this, query] {
        if (query->isText) {
            askForCaret(query);
        } else {
            finish(query);
        }
    });
}

void FocusTracker::askForCaret(const QueryPtr &query)
{
    Query *const q = query.get();
    const auto &[service, path] = q->object;
    QList<Question> questions{
        {service, path, textInterface, QStringLiteral("GetText"), {q->caret - 1, q->caret}, [q](const QDBusMessage &reply) {
             q->isAfterNewline = reply.arguments().value(0).toString() == QLatin1String("\n");
         }},
    };
    for (const CoordinateType type : {Screen, Window}) {
        const QString method = QStringLiteral("GetCharacterExtents");
        questions << Question{service, path, textInterface, method, {q->caret, type}, [q, type](const QDBusMessage &reply) {
            q->atCaret[type] = toRect(reply);
        }};
        questions << Question{service, path, textInterface, method, {q->caret - 1, type}, [q, type](const QDBusMessage &reply) {
            q->beforeCaret[type] = toRect(reply);
        }};
    }
    ask(query, questions, [this, query] {
        finish(query);
    });
}

void FocusTracker::ask(const QueryPtr &query, const QList<Question> &questions, const std::function<void()> &then)
{
    // the connection of libqaccessibilityclient, and of Qt for our own widgets
    const QDBusConnection bus(QStringLiteral("a11y"));
    const auto missing = std::make_shared<qsizetype>(questions.size());
    for (const Question &question : questions) {
        QDBusMessage message = QDBusMessage::createMethodCall(question.service, question.path, question.interface, question.method);
        message.setArguments(question.args);
        auto *watcher = new QDBusPendingCallWatcher(bus.asyncCall(message, 1000), this);
        connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, watcher, missing, query, then, use = question.use] {
            watcher->deleteLater();
            if (query != m_query && query != m_otherQuery) {
                return; // the focus is somewhere else by now
            }
            use(watcher->reply());
            if (--*missing == 0) {
                then();
            }
        });
    }
}

void FocusTracker::finish(const QueryPtr &query)
{
    const bool isSameWindow = query->window == windowId();
    if (!isSameWindow) {
        m_checkAgain.start();
    } else if (hasFocus(*query) && query->event > m_publishedEvent) {
        if (const auto pos = position(*query)) {
            if (m_pos != pos) {
                // A menu may not be in its place yet, and a page may still scroll
                // to the focus. Applications don't tell when that happens.
                m_checkAgain.start();
            }
            m_pos = pos;
            m_focus = query->object;
            m_posWindow = query->window;
            m_pid = query->pid;
            m_publishedEvent = query->event;
            publish();
        }
    }
    if (query == m_query) {
        m_query.reset();
        if (query->repeat) {
            start(m_query, query->object, query->isCertain && isSameWindow);
        }
    } else {
        const bool repeat = query->repeat;
        m_otherQuery.reset();
        if (repeat) {
            m_others << query->object;
        }
        if (!m_others.isEmpty()) {
            caretMoved(m_others.takeFirst());
        }
    }
}

bool FocusTracker::hasFocus(const Query &query) const
{
    if (query.isCertain) {
        return true;
    }
    return query.isFocused && (query.isInActiveWindow || !query.isWebPage) && !(m_window && m_window->isInactive(query.pid));
}

QString FocusTracker::windowId() const
{
    return m_window ? m_window->id() : QString();
}

std::optional<QPoint> FocusTracker::position(const Query &query) const
{
    // Some positions are in physical pixels: those of all that is in a web page
    // in Chromium, and those of characters in Firefox.
    const qreal scale = m_window ? m_window->scale() : qGuiApp->devicePixelRatio();
    const auto toLogical = [](const QRect &rect, qreal scale) {
        return QRectF(QPointF(rect.topLeft()) / scale, QSizeF(rect.size()) / scale).toRect();
    };
    // On Wayland, Firefox used to draw with the next integer scale before version
    // 146. That is only the default of a setting, so the other one is possible, too,
    // but in a large widget the first one may fit as well.
    QList<qreal> firefoxScales{scale};
    if (m_window) {
        firefoxScales.insert(query.toolkitVersion < 146 ? 0 : 1, std::ceil(scale));
    }
    const bool isQt = query.toolkit == QLatin1String("Qt");
    const bool isMenu = query.role == CheckMenuItemRole || query.role == MenuRole || query.role == MenuItemRole
        || query.role == PopupMenuRole || query.role == RadioMenuItemRole;
    const bool isPhysical = query.isWebPage && query.toolkit == QLatin1String("Chromium");
    const QRect widget = isPhysical ? toLogical(query.widget, scale) : query.widget;
    const QPoint toWindow = query.widgetInWindow.topLeft() - query.widget.topLeft();

    // At the end of a line there may be no width. KTextEditor never reports a
    // height, and a negative size at the end of a line.
    const auto isKnown = [&widget](const QRect &rect) {
        const bool hasSize = rect.width() >= 0 && rect.height() >= 0 && !rect.isNull();
        return hasSize || (!isDefault(rect) && widget.contains(rect.topLeft()));
    };
    const auto toCharacter = [&](const QRect *extents) {
        QRect rect = extents[Screen];
        if (!isKnown(rect)) {
            // GTK 4 only knows this one. In Chromium it is relative to the page.
            return isDefault(extents[Window]) ? QRect() : extents[Window].translated(-toWindow);
        }
        rect.setSize(rect.size().expandedTo(QSize(0, 0)));
        if (query.role == TerminalRole && isQt && widget.contains(rect.translated(widget.topLeft()))) {
            rect.translate(widget.topLeft()); // Konsole leaves that out
        }
        if (isPhysical) {
            return toLogical(rect, scale);
        }
        if (query.toolkit == QLatin1String("Gecko")) {
            for (const qreal scale : std::as_const(firefoxScales)) {
                if (const QRect logical = toLogical(rect, scale); widget.contains(logical.center())) {
                    return logical;
                }
            }
        }
        return rect;
    };

    QPoint pos;
    const QRect atCaret = toCharacter(query.atCaret);
    const QRect beforeCaret = toCharacter(query.beforeCaret);
    if (query.isText && isKnown(atCaret)) {
        pos = atCaret.center();
    } else if (query.isText && query.caret > 0 && isKnown(beforeCaret)) {
        // There is no character behind the end of the text.
        pos = query.isAfterNewline ? QPoint(widget.left(), beforeCaret.center().y() + beforeCaret.height())
                                   : QPoint(beforeCaret.right() + 1, beforeCaret.center().y());
    } else if (widget.isEmpty() || (query.isText && query.caret > 0 && m_focus == query.object && m_pos)) {
        return std::nullopt; // stay where the text cursor has been before
    } else if (query.isText) {
        // most likely there is no text: near the corner where it would begin
        pos = widget.topLeft() + QPoint(qMin(widget.width() / 2, 50), qMin(widget.height() / 2, 20));
    } else {
        pos = widget.center();
    }

    if (m_window) {
        pos += toWindow;
        if (query.toolkit == QLatin1String("GTK")) { // 4; it was "gtk" before
            pos += m_window->shadow(); // which it doesn't count
        } else if (isQt && isMenu && toWindow.isNull()) {
            // A menu is not in the window. Qt believes that all windows are in the
            // corner of their monitor.
            pos -= m_window->monitor();
        }
    }
    return pos;
}

void FocusTracker::publish()
{
    // An application may have answered after its window was left. The position is
    // used once that is active again.
    if (m_pos && !(m_window && m_window->isInactive(m_pid))) {
        Q_EMIT moved(m_window ? m_window->toDesktop(*m_pos) : *m_pos);
    }
}
