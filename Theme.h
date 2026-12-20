#pragma once
//
// QtGpsSync — Theme.h
// Author : Sylvain Deguire (VA2OPS)
// Accent that follows the LiaisonOS theme (user.json "theme" ->
// dashboard-<theme>.qss "accent=" marker, shared with the other LiaisonOS Qt
// apps). This is a GPS STATUS monitor, so its traffic-light colours are kept
// semantic: green #4ade80 = fix/OK, amber #fbbf24 = acquiring/warn, red
// #f87171 = lost/stop/abort, #9dbfad = muted log. Only the ACTION-accent folds
// onto the theme: the Sync button + running clock (#FFA500) and the GPS-Mode
// button + fix label (#60a5fa). Read ONCE and cached.
//
#include <QString>
#include <QFile>
#include <QDir>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>

namespace gpsTheme {
namespace detail {

struct Shades { QString accent = "#FFA500", bg = "#1a3a1a", mid = "#cc7a00"; };

inline const Shades &shades()
{
    static Shades s;
    static bool done = false;
    if (done) return s;
    done = true;
    QString theme = QStringLiteral("olive");
    QFile uj(QDir::homePath() + "/.config/liaisonos/user.json");
    if (uj.open(QIODevice::ReadOnly)) {
        const QString t = QJsonDocument::fromJson(uj.readAll())
                              .object().value(QStringLiteral("theme")).toString();
        if (!t.isEmpty()) theme = t.toLower();
        uj.close();
    }
    QFile q("/opt/liaisonos/conf/themes/dashboard-" + theme + ".qss");
    if (q.open(QIODevice::ReadOnly)) {
        const QString c = QString::fromUtf8(q.readAll());
        q.close();
        const QRegularExpressionMatch m = QRegularExpression(
            QStringLiteral("accent=(#[0-9a-fA-F]{6})\\s+bg=(#[0-9a-fA-F]{6})"
                           "\\s+mid=(#[0-9a-fA-F]{6})")).match(c);
        if (m.hasMatch()) { s.accent = m.captured(1); s.bg = m.captured(2); s.mid = m.captured(3); }
    }
    return s;
}

}  // namespace detail

inline QString accent() { return detail::shades().accent; }
inline QString mid()    { return detail::shades().mid; }
inline QString bg()     { return detail::shades().bg; }

inline QString themed(QString css)
{
    const QString a = detail::shades().accent;
    css.replace(QLatin1String("#FFA500"), a);   // Sync button + running clock
    css.replace(QLatin1String("#60a5fa"), a);   // GPS-Mode button + fix label
    return css;
}

}  // namespace gpsTheme
