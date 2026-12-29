#include "GpsSyncer.h"
#include <QThread>
#include <QDateTime>
#include <QElapsedTimer>
#include <QFile>
#include <QProcess>
#include <QMap>
#include <sys/time.h>
#include <sys/ioctl.h>
#include <linux/rtc.h>
#include <fcntl.h>
#include <unistd.h>
#include <cerrno>
#include <cstring>
#include <ctime>

// How long after the start of a second its sentence reaches this program: the
// receiver's own delay plus the time on the wire. Used as the sub-second part
// when the clock is set, instead of the old clock's own fraction (which left
// the new time up to a full second off).
static const long NMEA_LATENCY_MS = 150;

GpsSyncer::GpsSyncer(const QString &mac, QObject *parent)
    : QObject(parent), m_mac(mac)
{
}

void GpsSyncer::abort()
{
    m_abort = true;
}

int GpsSyncer::sdpChannel(const QString &output, QString *nameOut)
{
    // `sdptool browse` prints one record per service, separated by an empty
    // line. The name comes ONLY from its "Service Name:" line; the words
    // "Serial Port" also appear in every record's class list, which used to
    // overwrite the name - so the LiaisonGPS service was never preferred.
    struct Rec { QString name; int channel = -1; bool serial = false; };
    QList<Rec> recs; Rec cur; bool any = false;
    auto flush = [&]() { if (any) recs.append(cur); cur = Rec(); any = false; };
    for (const QString &raw : output.split('\n')) {
        const QString line = raw.trimmed();
        if (line.isEmpty()) { flush(); continue; }
        any = true;
        if (line.startsWith("Service Name:"))      cur.name = line.section(':', 1).trimmed();
        else if (line.contains("\"Serial Port\"")) cur.serial = true;
        else if (line.startsWith("Channel:"))      cur.channel = line.section(':', 1).trimmed().toInt();
    }
    flush();
    for (const Rec &r : recs)
        if (r.channel > 0 && r.name.contains("LiaisonGPS", Qt::CaseInsensitive)) {
            if (nameOut) *nameOut = r.name;
            return r.channel;
        }
    for (const Rec &r : recs)
        if (r.channel > 0 && (r.serial || r.name.contains("Serial Port", Qt::CaseInsensitive))) {
            if (nameOut) *nameOut = r.name.isEmpty() ? QString("Serial Port") : r.name;
            return r.channel;
        }
    return -1;
}

int GpsSyncer::sdpFindChannel()
{
    QProcess proc;
    proc.start("sdptool", {"browse", m_mac});
    if (!proc.waitForFinished(15000)) return -1;
    QString name;
    const int ch = sdpChannel(QString::fromUtf8(proc.readAllStandardOutput()), &name);
    if (ch > 0)
        emit status(QString("SDP: found service '%1' on channel %2").arg(name).arg(ch));
    return ch;
}

bool GpsSyncer::bindRfcomm(int channel)
{
    QProcess proc;
    proc.start("sudo", {"rfcomm", "bind", "1", m_mac, QString::number(channel)});
    proc.waitForFinished(5000);
    return proc.exitCode() == 0;
}

void GpsSyncer::releaseRfcomm()
{
    if (m_mac.startsWith("usb:")) return;      // USB GPS: no rfcomm to release
    QProcess proc;
    proc.start("sudo", {"rfcomm", "release", "1"});
    proc.waitForFinished(3000);
}

QString GpsSyncer::readLine(int timeoutMs)
{
    // The data comes in pieces that hold several sentences. What is left after
    // the line handed out STAYS for the next call (it used to be thrown away,
    // so the next call started in the middle of a sentence).
    while (!m_abort) {
        const int nl = m_buf.indexOf('\n');
        if (nl >= 0) {
            const QString line = QString::fromLatin1(m_buf.left(nl)).trimmed();
            m_buf = m_buf.mid(nl + 1);
            return line;
        }
        if (m_buf.size() > 8192) m_buf.clear();            // no line end in 8 kB: not GPS data
        if (!m_serial->waitForReadyRead(timeoutMs)) {
            // Nothing came. Because the GPS is silent - or because it is GONE?
            const QSerialPort::SerialPortError e = m_serial->error();
            if (e == QSerialPort::ResourceError || e == QSerialPort::ReadError
                || e == QSerialPort::DeviceNotFoundError || e == QSerialPort::PermissionError)
                m_lost = true;
            return QString();
        }
        m_buf += m_serial->readAll();
    }
    return QString();
}

bool GpsSyncer::setSystemClock(time_t epoch, long subsecUs)
{
    struct timeval tv;
    tv.tv_sec  = epoch;
    tv.tv_usec = subsecUs;
    return settimeofday(&tv, nullptr) == 0;
}

QString GpsSyncer::writeHardwareClock()
{
    // The clock on the main board keeps the time through a power-off: without
    // it an offline station boots with a wrong clock. It is written HERE,
    // directly (the "hwclock" tool is not in the LiaisonOS image, and its
    // absence was never noticed because its result was thrown away).
    time_t now = ::time(nullptr);
    struct tm t; memset(&t, 0, sizeof t);
    // UTC unless this computer keeps its hardware clock in local time
    // (third line of /etc/adjtime says LOCAL - a dual boot with Windows).
    bool local = false;
    QFile adj("/etc/adjtime");
    if (adj.open(QIODevice::ReadOnly))
        local = QString::fromLatin1(adj.readAll()).split('\n').value(2).trimmed() == "LOCAL";
    if (local) localtime_r(&now, &t); else gmtime_r(&now, &t);

    QString why;
    for (const char *dev : {"/dev/rtc0", "/dev/rtc"}) {
        const int fd = ::open(dev, O_WRONLY | O_CLOEXEC);
        if (fd < 0) { why = QString("%1: %2").arg(dev, strerror(errno)); continue; }
        struct rtc_time rt; memset(&rt, 0, sizeof rt);
        rt.tm_sec = t.tm_sec; rt.tm_min = t.tm_min; rt.tm_hour = t.tm_hour;
        rt.tm_mday = t.tm_mday; rt.tm_mon = t.tm_mon; rt.tm_year = t.tm_year;
        const int rc = ::ioctl(fd, RTC_SET_TIME, &rt);
        const int err = errno;
        ::close(fd);
        if (rc == 0) return QString();
        why = QString("%1: %2").arg(dev, strerror(err));
    }
    return why.isEmpty() ? QString("no hardware clock device") : why;
}

void GpsSyncer::endRun(bool success, const RmcFix &fix, long code)
{
    if (m_serial) { m_serial->close(); m_serial = nullptr; }
    releaseRfcomm();
    emit finished(success, fix, code);
}

void GpsSyncer::run()
{
    // A USB GPS (source "usb:<device>") is read straight from its own port:
    // no Bluetooth lookup, no rfcomm.
    const bool usb = m_mac.startsWith("usb:");
    m_usb = usb;
    const QString usbDev = usb ? m_mac.mid(4) : QString();
    if (usb) {
        emit status("USB GPS: " + usbDev);
        // The port must be ours alone while we read the time from it.
        QProcess::execute("/usr/bin/systemctl", {"stop", "gpsd.socket", "gpsd.service"});
    } else {
        // ---- Step 1: SDP lookup ----
        emit status("Looking up SDP channel...");
        int channel = sdpFindChannel();
        if (m_abort) { emit status("Aborted."); emit finished(false, RmcFix{}, -1); return; }
        if (channel < 0) {
            emit status("ERROR: Could not find GPS service via SDP");
            emit finished(false, RmcFix{}, 0);
            return;
        }

        // ---- Step 2: bind rfcomm1 ----
        emit status(QString("Binding rfcomm1 to %1 channel %2...").arg(m_mac).arg(channel));
        releaseRfcomm();   // release any stale binding first
        const bool bound = bindRfcomm(channel);
        if (m_abort) { releaseRfcomm(); emit status("Aborted."); emit finished(false, RmcFix{}, -1); return; }
        if (!bound) {
            emit status("ERROR: rfcomm bind failed");
            emit finished(false, RmcFix{}, 0);
            return;
        }
    }

    // ---- Step 3: open serial port ----
    QSerialPort serial;
    m_serial = &serial;
    m_buf.clear(); m_lost = false;
    serial.setPortName(usb ? usbDev : QString("/dev/rfcomm1"));
    serial.setBaudRate(QSerialPort::Baud9600);
    serial.setDataBits(QSerialPort::Data8);
    serial.setParity(QSerialPort::NoParity);
    serial.setStopBits(QSerialPort::OneStop);
    serial.setFlowControl(QSerialPort::NoFlowControl);

    if (!serial.open(QIODevice::ReadOnly)) {
        emit status(QString("ERROR: Cannot open %1 — %2")
                        .arg(usb ? usbDev : QString("rfcomm1"), serial.errorString()));
        m_serial = nullptr;
        releaseRfcomm();
        emit finished(false, RmcFix{}, 0);
        return;
    }

    emit status("Connected — waiting for GPS fix (up to 90 seconds)...");

    // ---- Phase 1: the first valid fix, within 90 seconds of real time -------
    // (It used to be counted in lines: a receiver still acquiring gave up after
    // about 25 s, and a silent port could sit for 10 minutes.)
    RmcFix first;
    QElapsedTimer waited; waited.start();
    bool anyData = false;
    qint64 lastSaid = 0;
    while (!m_abort && !m_lost && waited.elapsed() < 90000) {
        const QString line = readLine(2000);
        if (!line.isEmpty()) {
            anyData = true;
            if (NmeaParser::parseRmc(line, first)) break;
        }
        if (waited.elapsed() - lastSaid >= 15000) {
            lastSaid = waited.elapsed();
            emit status(anyData
                ? QString("Still waiting for a fix (%1 s) — the GPS sends data but has no position yet").arg(lastSaid / 1000)
                : QString("Still waiting (%1 s) — NO data from the GPS so far").arg(lastSaid / 1000));
        }
    }
    if (m_abort) { emit status("Aborted."); endRun(false, RmcFix{}, -1); return; }
    if (m_lost)  { emit status("ERROR: the GPS was disconnected (unplugged, or the Bluetooth link dropped)"); endRun(false, RmcFix{}, 0); return; }
    if (!first.valid) {
        emit status(anyData
            ? "ERROR: no GPS fix after 90 seconds — the GPS sends data but has no position (is it outdoors?)"
            : "ERROR: no data at all from the GPS in 90 seconds (wrong device, or the phone GPS app is not running)");
        endRun(false, RmcFix{}, 0);
        return;
    }

    emit status(QString("GPS fix: %1/%2/%3 %4:%5:%6 UTC  Lat:%7 Lon:%8  Grid:%9")
        .arg(first.year).arg(first.mon,2,10,QChar('0')).arg(first.day,2,10,QChar('0'))
        .arg(first.hour,2,10,QChar('0')).arg(first.min,2,10,QChar('0')).arg(first.sec,2,10,QChar('0'))
        .arg(first.lat, 0, 'f', 5).arg(first.lon, 0, 'f', 5)
        .arg(NmeaParser::toGrid(first.lat, first.lon)));

    emit status("Waiting for live GPS data (one new second per second)...");

    // ---- Phase 2: find the LIVE stream, then set the clock ------------------
    // Old data waiting in the link comes out in a burst, a few milliseconds
    // apart; live data comes one second apart. "Live" is decided from that
    // spacing, measured on a clock that never jumps - NOT from comparing with
    // the system clock, which is the very thing being corrected. (Comparing
    // with it meant a clock that ran AHEAD could never be set.)
    RmcFix prev = first;
    RmcFix current;
    bool   found = false;
    QElapsedTimer mono; mono.start();
    qint64 lastTransition = -1;
    int    liveGaps = 0;
    qint64 offsetBeforeMs = 0;
    const qint64 phase2Start = mono.elapsed();

    while (!m_abort && !m_lost && mono.elapsed() - phase2Start < 30000) {
        const QString line = readLine(2000);
        if (line.isEmpty()) continue;
        if (!NmeaParser::parseRmc(line, current)) continue;
        const qint64 arrived = mono.elapsed();
        const qint64 wallMs  = QDateTime::currentMSecsSinceEpoch();

        const time_t tPrev    = NmeaParser::toEpoch(prev);
        const time_t tCurrent = NmeaParser::toEpoch(current);
        prev = current;
        if (tCurrent == tPrev) continue;                   // same second again

        const qint64 gap = (lastTransition < 0) ? -1 : arrived - lastTransition;
        lastTransition = arrived;
        // one GPS second later, about one real second later: live
        // (600-1400 ms: a Bluetooth link delivers with some jitter; old data comes a few ms apart)
        if (tCurrent == tPrev + 1 && gap >= 600 && gap <= 1400) ++liveGaps; else liveGaps = 0;
        if (liveGaps < 2) continue;                        // twice in a row, to be sure

        offsetBeforeMs = wallMs - (qint64(tCurrent) * 1000 + NMEA_LATENCY_MS);
        emit status(QString("GPS data is live — the clock was %1%2 s off. Setting it...")
                        .arg(offsetBeforeMs > 0 ? "+" : "").arg(offsetBeforeMs / 1000.0, 0, 'f', 1));
        if (!setSystemClock(tCurrent, NMEA_LATENCY_MS * 1000L)) {
            emit status("ERROR: settimeofday failed — need root");
            endRun(false, current, 0);
            return;
        }
        found = true;
        emit status(QString("Clock set: %1-%2-%3 %4:%5:%6 UTC")
            .arg(current.year).arg(current.mon,2,10,QChar('0')).arg(current.day,2,10,QChar('0'))
            .arg(current.hour,2,10,QChar('0')).arg(current.min,2,10,QChar('0')).arg(current.sec,2,10,QChar('0')));
        break;
    }

    if (m_abort) { emit status("Aborted."); endRun(false, RmcFix{}, -1); return; }
    if (m_lost)  { emit status("ERROR: the GPS was disconnected (unplugged, or the Bluetooth link dropped)"); endRun(false, first, 0); return; }
    if (!found) {
        emit status("ERROR: the clock was NOT set — the GPS data never settled to one new second per second in 30 s");
        // The fix of Phase 1 is still good: it is returned so the grid can be
        // updated even though the clock was not set.
        endRun(false, first, 0);
        return;
    }

    // ---- Phase 3: check the result, in milliseconds --------------------------
    emit status("Verifying clock accuracy...");

    RmcFix vprev = current;
    RmcFix vcurrent;
    bool verified = false;
    const qint64 verifyStart = mono.elapsed();

    while (!m_abort && !m_lost && mono.elapsed() - verifyStart < 10000) {
        const QString line = readLine(2000);
        if (line.isEmpty()) continue;
        if (!NmeaParser::parseRmc(line, vcurrent)) continue;
        const qint64 wallMs = QDateTime::currentMSecsSinceEpoch();
        const time_t vtPrev    = NmeaParser::toEpoch(vprev);
        const time_t vtCurrent = NmeaParser::toEpoch(vcurrent);
        vprev = vcurrent;
        if (vtCurrent == vtPrev) continue;

        const qint64 deltaMs = wallMs - (qint64(vtCurrent) * 1000 + NMEA_LATENCY_MS);
        verified = true;
        emit verifyResult(long(deltaMs));
        if (deltaMs > 500 || deltaMs < -500) {
            emit status(QString("Correction applied: the clock was still %1%2 ms off")
                            .arg(deltaMs > 0 ? "+" : "").arg(deltaMs));
            setSystemClock(vtCurrent, NMEA_LATENCY_MS * 1000L);
        } else {
            emit status(QString("Verification OK — clock within %1 ms of GPS").arg(qAbs(deltaMs)));
        }
        break;
    }

    // ---- The hardware clock, and the truth about it ---------------------------
    const QString rtc = writeHardwareClock();
    if (rtc.isEmpty())
        emit status("Hardware clock updated — the time is kept through a power-off");
    else
        emit status("WARNING: the hardware clock was NOT updated (" + rtc + ") — "
                    "after a power-off without Internet the clock will be wrong again");

    if (m_abort) { emit status("Aborted (the clock had already been set)."); endRun(true, current, -1); return; }
    if (!verified)
        emit status("Clock set, but NOT verified — no further GPS second was read in 10 s");
    endRun(true, current, verified ? 0 : 1);
}
