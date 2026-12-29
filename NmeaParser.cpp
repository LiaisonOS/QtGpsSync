#include "NmeaParser.h"
#include <QStringList>
#include <cstring>
#include <cmath>

bool NmeaParser::parseRmc(const QString &line, RmcFix &fix)
{
    // Accept $GPRMC and $GNRMC
    if (!line.startsWith("$GPRMC") && !line.startsWith("$GNRMC"))
        return false;

    // The checksum is CHECKED: a sentence damaged on the way (Bluetooth, a
    // noisy cable) must never set the clock or move the station. It is the
    // XOR of every character between '$' and '*'.
    const int star = line.lastIndexOf('*');
    if (star < 0 || line.length() < star + 3)
        return false;
    {
        unsigned char sum = 0;
        const QByteArray raw = line.mid(1, star - 1).toLatin1();
        for (char c : raw) sum ^= static_cast<unsigned char>(c);
        bool ok = false;
        const int want = line.mid(star + 1, 2).toInt(&ok, 16);
        if (!ok || want != sum) return false;
    }
    const QString stripped = line.left(star);

    QStringList f = stripped.split(',');
    // $GNRMC,HHMMSS.ss,A,LLLL.LL,a,YYYYY.YY,a,x.x,x.x,DDMMYY,...
    if (f.size() < 10)
        return false;

    // Status must be A (active)
    if (f[2].trimmed() != "A")
        return false;

    // Everything is read into a copy first: `fix` is only touched when the
    // whole sentence is sound.
    RmcFix r;
    bool ok1 = false, ok2 = false, ok3 = false;

    // Time: HHMMSS or HHMMSS.ss
    const QString timeStr = f[1];
    if (timeStr.length() < 6)
        return false;
    r.hour = timeStr.mid(0, 2).toInt(&ok1);
    r.min  = timeStr.mid(2, 2).toInt(&ok2);
    r.sec  = timeStr.mid(4, 2).toInt(&ok3);
    if (!ok1 || !ok2 || !ok3 || r.hour > 23 || r.min > 59 || r.sec > 60 || r.hour < 0 || r.min < 0 || r.sec < 0)
        return false;

    // Date: DDMMYY
    const QString dateStr = f[9];
    if (dateStr.length() < 6)
        return false;
    r.day  = dateStr.mid(0, 2).toInt(&ok1);
    r.mon  = dateStr.mid(2, 2).toInt(&ok2);
    const int yr2 = dateStr.mid(4, 2).toInt(&ok3);
    r.year = 2000 + yr2;
    // (a receiver with a dead backup battery reports an old date: before 2024
    // is refused - this software did not exist then)
    if (!ok1 || !ok2 || !ok3 || r.day < 1 || r.day > 31 || r.mon < 1 || r.mon > 12 || r.year < 2024)
        return false;

    // Position: BOTH must be there and make sense. An "active" sentence with
    // empty position fields used to pass as latitude 0, longitude 0.
    const QString latStr = f[3], latDir = f[4].trimmed();
    const QString lonStr = f[5], lonDir = f[6].trimmed();
    if (latStr.length() < 4 || lonStr.length() < 5) return false;
    if ((latDir != "N" && latDir != "S") || (lonDir != "E" && lonDir != "W")) return false;
    const double rawLat = latStr.toDouble(&ok1);
    const double rawLon = lonStr.toDouble(&ok2);
    if (!ok1 || !ok2) return false;
    const int    degLat = (int)(rawLat / 100);
    const double minLat = rawLat - degLat * 100;
    const int    degLon = (int)(rawLon / 100);
    const double minLon = rawLon - degLon * 100;
    if (degLat > 90 || degLon > 180 || minLat >= 60.0 || minLon >= 60.0) return false;
    r.lat = degLat + minLat / 60.0;
    r.lon = degLon + minLon / 60.0;
    if (r.lat > 90.0 || r.lon > 180.0) return false;
    if (latDir == "S") r.lat = -r.lat;
    if (lonDir == "W") r.lon = -r.lon;

    r.valid = true;
    fix = r;
    return true;
}

time_t NmeaParser::toEpoch(const RmcFix &fix)
{
    struct tm t;
    memset(&t, 0, sizeof(t));
    t.tm_year = fix.year - 1900;
    t.tm_mon  = fix.mon  - 1;
    t.tm_mday = fix.day;
    t.tm_hour = fix.hour;
    t.tm_min  = fix.min;
    t.tm_sec  = fix.sec;
    t.tm_isdst = 0;
    return timegm(&t);
}

QString NmeaParser::toGrid(double lat, double lon)
{
    // Maidenhead locator (6-char)
    lon += 180.0;
    lat += 90.0;

    int fieldLon = (int)(lon / 20);
    int fieldLat = (int)(lat / 10);
    int squareLon = (int)((lon - fieldLon * 20) / 2);
    int squareLat = (int)((lat - fieldLat * 10) / 1);
    int subLon = (int)((lon - fieldLon * 20 - squareLon * 2) * 12);
    int subLat = (int)((lat - fieldLat * 10 - squareLat)     * 24);

    QString grid;
    grid += QChar('A' + fieldLon);
    grid += QChar('A' + fieldLat);
    grid += QChar('0' + squareLon);
    grid += QChar('0' + squareLat);
    grid += QChar('a' + subLon);
    grid += QChar('a' + subLat);
    return grid;
}
