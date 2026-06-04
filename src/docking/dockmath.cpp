// SPDX-FileCopyrightText: 2026 Renato Oliveira <renatorroliveira@gmail.com>
// SPDX-License-Identifier: GPL-2.0-or-later
#include "dockmath.h"

namespace KMagDock {

QRect stripRect(const QRect &a, Edge edge, int thickness)
{
    switch (edge) {
    case Edge::Top:    return QRect(a.x(), a.y(), a.width(), thickness);
    case Edge::Bottom: return QRect(a.x(), a.y() + a.height() - thickness, a.width(), thickness);
    case Edge::Left:   return QRect(a.x(), a.y(), thickness, a.height());
    case Edge::Right:  return QRect(a.x() + a.width() - thickness, a.y(), thickness, a.height());
    }
    return QRect();
}

int maxThickness(const QRect &a, Edge edge)
{
    const bool horizontal = edge == Edge::Top || edge == Edge::Bottom;
    return qMax(MinThickness, (horizontal ? a.height() : a.width()) * 3 / 4);
}

QRect workArea(const QRect &g, const QRect &v, const QList<Strut> &struts)
{
    QRect a = g;
    // A strut belongs to the screen that its inner border crosses.
    for (const Strut &s : struts) {
        const bool rowsLeft = s.v[1] <= g.bottom() && s.v[2] >= g.top();
        const bool rowsRight = s.v[4] <= g.bottom() && s.v[5] >= g.top();
        const bool columnsTop = s.v[7] <= g.right() && s.v[8] >= g.left();
        const bool columnsBottom = s.v[10] <= g.right() && s.v[11] >= g.left();
        const int left = v.x() + int(s.v[0]);
        const int right = v.x() + v.width() - int(s.v[3]);
        const int top = v.y() + int(s.v[6]);
        const int bottom = v.y() + v.height() - int(s.v[9]);
        if (s.v[0] > 0 && rowsLeft && left > a.left() && left <= g.right()) {
            a.setLeft(left);
        }
        if (s.v[3] > 0 && rowsRight && right <= a.right() && right > g.left()) {
            a.setRight(right - 1);
        }
        if (s.v[6] > 0 && columnsTop && top > a.top() && top <= g.bottom()) {
            a.setTop(top);
        }
        if (s.v[9] > 0 && columnsBottom && bottom <= a.bottom() && bottom > g.top()) {
            a.setBottom(bottom - 1);
        }
    }
    return a.isValid() ? a : g;
}

Strut extendedStrut(const QRect &g, const QRect &a, const QRect &v, Edge edge, int thickness)
{
    Strut s{};
    const int resTop    = a.y() - g.y();
    const int resBottom = (g.y() + g.height()) - (a.y() + a.height());
    const int resLeft   = a.x() - g.x();
    const int resRight  = (g.x() + g.width()) - (a.x() + a.width());
    switch (edge) {
    case Edge::Top:
        s.v[6] = (g.y() - v.y()) + resTop + thickness;   // top_width (root-relative)
        s.v[7] = a.x();                                  // top_start_x
        s.v[8] = a.x() + a.width() - 1;                  // top_end_x
        break;
    case Edge::Bottom:
        s.v[9]  = (v.y() + v.height()) - (g.y() + g.height()) + resBottom + thickness; // bottom_width
        s.v[10] = a.x();                                 // bottom_start_x
        s.v[11] = a.x() + a.width() - 1;                 // bottom_end_x
        break;
    case Edge::Left:
        s.v[0] = (g.x() - v.x()) + resLeft + thickness;  // left_width
        s.v[1] = a.y();                                  // left_start_y
        s.v[2] = a.y() + a.height() - 1;                 // left_end_y
        break;
    case Edge::Right:
        s.v[3] = (v.x() + v.width()) - (g.x() + g.width()) + resRight + thickness; // right_width
        s.v[4] = a.y();                                  // right_start_y
        s.v[5] = a.y() + a.height() - 1;                 // right_end_y
        break;
    }
    return s;
}

bool edgeIsOnOuterBorder(const QRect &g, const QRect &v, Edge edge)
{
    switch (edge) {
    case Edge::Top:    return g.y() == v.y();
    case Edge::Bottom: return (g.y() + g.height()) == (v.y() + v.height());
    case Edge::Left:   return g.x() == v.x();
    case Edge::Right:  return (g.x() + g.width()) == (v.x() + v.width());
    }
    return false;
}

} // namespace KMagDock
