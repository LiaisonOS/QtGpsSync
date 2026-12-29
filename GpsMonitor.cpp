#include "GpsMonitor.h"
#include "NmeaParser.h"
#include "GpsSyncer.h"
#include <cmath>
#include <QDateTime>
#include <QJsonObject>
#include <QJsonDocument>
#include <QThread>
#include <QFile>
#include <QFileInfo>
#include <QMap>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <cstring>

#define RFCOMM_DEV  "/dev/rfcomm1"
#define ET_GPS_LINK "/dev/et-gps"
#define SYSTEMCTL   "/usr/bin/systemctl"

GpsMonitor::GpsMonitor(const QString &mac, QObject *parent)
    : QObject(parent), m_mac(mac)
{
}

int GpsMonitor::sdpFindChannel()
{
    QProcess proc;
    proc.start("sdptool", {"browse", m_mac});
    if (!proc.waitForFinished(15000)) return -1;
    QString name;
    const int ch = GpsSyncer::sdpChannel(QString::fromUtf8(proc.readAllStandardOutput()), &name);
    if (ch > 0)
        emit status(QString("SDP: found '%1' on channel %2").arg(name).arg(ch));
    return ch;
}

bool GpsMonitor::waitStop(int ms)
{
    for (int waited = 0; waited < ms; waited += 100) {
        if (m_stop) return true;
        QThread::msleep(100);
    }
    return m_stop;
}

void GpsMonitor::rememberLink()
{
    if (m_prevKnown) return;
    m_prevKnown = true;
    const QFileInfo fi(ET_GPS_LINK);
    m_prevLink = fi.isSymLink() ? fi.symLinkTarget() : QString();
    if (m_prevLink.contains("rfcomm")) m_prevLink.clear();     // an old link of ours: nothing to give back
}

bool GpsMonitor::bindRfcomm(int channel)
{
    QProcess proc;
    proc.start("sudo", {"rfcomm", "bind", "1", m_mac, QString::number(channel)});
    proc.waitForFinished(5000);
    return proc.exitCode() == 0;
}

void GpsMonitor::releaseRfcomm()
{
    QProcess proc;
    proc.start("sudo", {"rfcomm", "release", "1"});
    proc.waitForFinished(3000);
}

void GpsMonitor::createSymlink()
{
    rememberLink();
    QProcess::execute("sudo", {"ln", "-sf", RFCOMM_DEV, ET_GPS_LINK});
}

void GpsMonitor::removeSymlink()
{
    // A GPS the system had set up before (a radio's own GPS, a USB dongle)
    // gets its link BACK; only a link that did not exist before is removed.
    if (!m_prevLink.isEmpty() && QFile::exists(m_prevLink)) {
        QProcess::execute("sudo", {"ln", "-sf", m_prevLink, ET_GPS_LINK});
        emit status("/dev/et-gps given back to " + m_prevLink);
    } else {
        QProcess::execute("sudo", {"rm", "-f", ET_GPS_LINK});
    }
    m_prevKnown = false; m_prevLink.clear();
}

// The GPS service (gpsd) is started and stopped HERE, by the operator's own
// Start/Stop - no script, no automatic start when something is plugged in.
bool GpsMonitor::startGpsd()
{
    // Bluetooth: 5 s for the link first, as before - but waited HERE, so that
    // Stop cancels it. (It used to be a separate "wait 5 s then restart"
    // command nothing could cancel: the service came back after Stop.)
    if (!isUsb() && waitStop(5000)) return false;
    // Started and CHECKED: "GPS mode active" is never said over a service
    // that did not start.
    const int rc = QProcess::execute(SYSTEMCTL, {"restart", "gpsd"});
    if (rc != 0) {
        emit status(QString("ERROR: the GPS service (gpsd) did not start (systemctl answered %1)").arg(rc));
        return false;
    }
    return true;
}

void GpsMonitor::stopGpsd()
{
    QProcess::execute(SYSTEMCTL, {"stop", "gpsd.socket", "gpsd.service"});
}

bool GpsMonitor::rfcommConnected()
{
    QProcess proc;
    proc.start("rfcomm", {"show", "1"});
    proc.waitForFinished(3000);
    return proc.readAllStandardOutput().toLower().contains("connected");
}

void GpsMonitor::start()
{
    m_stop = false;

    if (isUsb()) { startUsb(); return; }

    // SDP lookup
    emit status("Looking up SDP channel...");
    int channel = sdpFindChannel();
    m_channel = channel;
    if (m_stop) { emit failed("Stopped."); emit finished(); return; }
    if (channel < 0) {
        emit status("ERROR: Could not find GPS service via SDP");
        emit failed("the phone's GPS service was not found");
        emit finished();
        return;
    }

    // Bind rfcomm
    emit status(QString("Binding rfcomm1 to %1 channel %2...").arg(m_mac).arg(channel));
    releaseRfcomm();
    const bool bound = bindRfcomm(channel);
    if (m_stop) { releaseRfcomm(); emit failed("Stopped."); emit finished(); return; }
    if (!bound) {
        emit status("ERROR: rfcomm bind failed");
        emit failed("the Bluetooth serial port could not be bound");
        emit finished();
        return;
    }

    // Symlink + gpsd
    emit status("Creating /dev/et-gps symlink...");
    createSymlink();
    emit status("Starting gpsd...");
    const bool gpsdUp = startGpsd();
    if (m_stop) { cleanup(); return; }
    if (!gpsdUp) {
        // (cleanup() ends with disconnected() + finished(): the window is free again)
        cleanup();
        return;
    }

    // Wait for rfcomm to become active (up to 30s)
    emit status("Waiting for GPS connection...");
    bool up = false;
    for (int i = 0; i < 30 && !m_stop; i++) {
        if (rfcommConnected()) { up = true; break; }
        QThread::sleep(1);
    }
    // NOT connected after 30 s is said as it is - never "active - connected".
    // GPS Mode keeps trying until the phone answers or Stop is pressed.
    while (!up && !m_stop) {
        emit status("Not connected yet — retrying (is the LiaisonGPS app running on the phone?)");
        up = reconnect();
    }

    if (m_stop) {
        cleanup();
        return;
    }

    m_running = true;
    emit status("GPS mode active — connected to " + m_mac);
    // Time: chrony reads the GPS time gpsd publishes (refclock SHM 0, refid
    // NMEA). Restart it now so time discipline is active for this GPS session
    // whatever state chrony was left in.
    if (QProcess::execute("sudo", {"/bin/systemctl", "restart", "chrony"}) == 0)
        emit status("Time: chrony restarted — following GPS time");
    else
        emit status("WARNING: the time service (chrony) did NOT restart — the clock may not follow the GPS");
    notify("gps:start");
    notify("gps:running");
    emit connected();

    // Monitor loop — check connection every 2s, send pulse every 15s
    int pulseCounter = 0;
    while (!m_stop) {
        QThread::sleep(2);
        pulseCounter += 2;

        if (!rfcommConnected()) {
            // In a car the Bluetooth link drops all the time. GPS Mode must
            // NOT give up: keep re-binding and restarting gpsd until the GPS
            // is back, or until the operator stops GPS Mode.
            notify("gps:warn");
            emit status("GPS link lost — reconnecting...");
            if (reconnect()) {
                emit status("GPS link restored");
                notify("gps:running");
                pulseCounter = 15;          // check the fix right away
            }
            continue;
        }

        if (pulseCounter >= 15) {
            checkFix();
            pulseCounter = 0;
        }
    }

    notify("gps:stop");
    cleanup();
}

// One look at the GPS service: is there a fix? Send the position, report the
// time lock. Used by both sources (Bluetooth and USB).
void GpsMonitor::checkFix()
{
    // Check if gpsd has a fresh fix via gpspipe
    QProcess gp;
    gp.start("gpspipe", {"-w", "-n", "10"});
    bool hasFix = false;
    bool havePos = false;
    bool anyReport = false;
    double fixLat = 0.0, fixLon = 0.0;
    // A slow source does not deliver ten reports in 9 s: what DID arrive is
    // still read (it used to be thrown away, and a working GPS read "no fix").
    if (!gp.waitForFinished(9000)) { gp.kill(); gp.waitForFinished(1000); }
    {
        QString out = gp.readAllStandardOutput();
        for (const QString &line : out.split('\n')) {
            if (line.contains("\"class\":\"TPV\"")) {
                anyReport = true;
                // A fix is a POSITION (2D or 3D). A receiver that only knows the
                // time - indoors - has no fix, whatever it reports.
                const QJsonObject tpv = QJsonDocument::fromJson(line.toUtf8()).object();
                if (tpv.value("mode").toInt() >= 2
                    && tpv.contains("lat") && tpv.contains("lon")) {
                    hasFix = true;
                    fixLat = tpv.value("lat").toDouble();   // the LAST one of the batch (freshest)
                    fixLon = tpv.value("lon").toDouble();
                    havePos = true;
                }
            }
        }
    }
    if (hasFix) {
        notify("gps:running");
        emit status("GPS: fix active");
        if (havePos) sendPosition(fixLat, fixLon);
        reportTimeLock();
    } else {
        notify("gps:warn");
        emit status(anyReport ? "GPS: no position fix (the receiver is heard, but has no position — outdoors?)"
                              : "GPS: no data from the GPS service");
    }
}

// GPS Mode on a USB GPS. The operator picked the device and pressed GPS Mode:
// point /dev/et-gps at it, start the GPS service, follow the fix. It ends when
// the operator presses Stop, or when the GPS is unplugged.
void GpsMonitor::startUsb()
{
    const QString dev = usbDev();
    if (!QFile::exists(dev)) {
        emit status("ERROR: the USB GPS is not plugged in (" + dev + ")");
        emit failed("the USB GPS is not plugged in");
        emit finished();
        return;
    }
    const QString real = QFileInfo(dev).canonicalFilePath();
    emit status("USB GPS: " + real);

    // /dev/et-gps is what the GPS service reads. Leave it alone if it already
    // points at this device; otherwise make it, and remove it again at the end.
    m_madeLink = false;
    if (QFileInfo(ET_GPS_LINK).canonicalFilePath() != real) {
        emit status("Creating /dev/et-gps symlink...");
        rememberLink();                    // another GPS may hold it: it gets it back at the end
        QProcess::execute("sudo", {"ln", "-sf", real, ET_GPS_LINK});
        m_madeLink = true;
    }
    if (QFileInfo(ET_GPS_LINK).canonicalFilePath() != real) {
        emit status("ERROR: could not point /dev/et-gps at the USB GPS");
        emit failed("/dev/et-gps could not be pointed at the USB GPS");
        emit finished();
        return;
    }
    emit status("Starting gpsd...");
    if (!startGpsd()) {
        if (m_madeLink) removeSymlink();
        emit failed("the GPS service (gpsd) did not start");
        emit finished();
        return;
    }

    m_running = true;
    emit status("GPS mode active — USB GPS " + real);
    if (QProcess::execute("sudo", {"/bin/systemctl", "restart", "chrony"}) == 0)
        emit status("Time: chrony restarted — following GPS time");
    else
        emit status("WARNING: the time service (chrony) did NOT restart — the clock may not follow the GPS");
    notify("gps:start");
    notify("gps:running");
    emit connected();

    int pulseCounter = 10;                 // first fix check a few seconds in
    while (!m_stop) {
        QThread::sleep(2);
        pulseCounter += 2;
        if (!QFile::exists(dev)) {
            notify("gps:warn");
            emit status("USB GPS unplugged — GPS mode stops");
            break;
        }
        if (pulseCounter >= 15) {
            checkFix();
            pulseCounter = 0;
        }
    }

    notify("gps:stop");
    emit status("Stopping gpsd...");
    stopGpsd();
    if (m_madeLink) {
        emit status("Removing /dev/et-gps symlink...");
        removeSymlink();
    }
    m_running = false;
    emit disconnected();
    emit finished();
}

void GpsMonitor::stop()
{
    m_stop = true;
}

void GpsMonitor::notify(const QString &msg)
{
    // Send UDP datagram to et-dashboard GPS notify socket
    int fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (fd < 0) return;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, "/tmp/et-gps-notify.sock", sizeof(addr.sun_path) - 1);

    QByteArray data = msg.toUtf8();
    sendto(fd, data.constData(), data.size(), 0,
           (struct sockaddr *)&addr, sizeof(addr));
    close(fd);
}

// GPS Mode: report the position to QtDashboard, which writes it to user.json
// (both the liaisonos and the legacy emcomm-tools copy). Sent on EVERY pulse
// with a fix: keeping the station's position current is the purpose of GPS
// Mode, especially for a mobile station.
void GpsMonitor::sendPosition(double lat, double lon)
{
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    QJsonObject obj;
    obj["grid"] = NmeaParser::toGrid(lat, lon);
    obj["lat"]  = lat;
    obj["lon"]  = lon;
    notify(QString::fromUtf8(QJsonDocument(obj).toJson(QJsonDocument::Compact)));
    m_posSent  = true;
    m_sentLat  = lat;
    m_sentLon  = lon;
    m_sentAtMs = now;
    emit status(QString("Position sent: %1  (%2, %3)")
                    .arg(obj["grid"].toString())
                    .arg(lat, 0, 'f', 5).arg(lon, 0, 'f', 5));
}

// Is the system clock actually following the GPS? chrony's tracking report
// names the reference it is synced to; "NMEA" is the GPS (refclock SHM 0).
void GpsMonitor::reportTimeLock()
{
    // chrony's view of the clock. The GPS is the refclock "NMEA"; with -n the
    // reference may print as its hex refid 4E4D4541, so accept both forms.
    auto run = [](const QStringList &args) {
        QProcess cp;
        cp.start("chronyc", args);
        if (!cp.waitForFinished(3000)) return QString();
        return QString::fromUtf8(cp.readAllStandardOutput());
    };
    const QString tracking = run({"-n", "tracking"});
    if (tracking.isEmpty()) { emit status("Time: chrony not answering"); return; }

    QString ref, offset, leap;
    for (const QString &line : tracking.split('\n')) {
        if (line.startsWith("Reference ID")) ref    = line.section(':', 1).trimmed();
        if (line.startsWith("System time"))  offset = line.section(':', 1).trimmed();
        if (line.startsWith("Leap status"))  leap   = line.section(':', 1).trimmed();
    }
    const bool onGps = ref.contains("NMEA") || ref.contains("4E4D4541");
    if (onGps) {
        m_unsyncSinceMs = 0;
        emit status(QString("Time: locked to GPS  (%1)").arg(offset));
        return;
    }

    // Not on GPS: say WHY, so a healthy clock never reads as a fault.
    // State of the NMEA line in `chronyc sources`: * selected, + combined,
    // - not combined, ? unusable/collecting, x falseticker, ~ too variable.
    QChar gpsState = '?';
    bool gpsListed = false;
    for (const QString &line : run({"-n", "sources"}).split('\n'))
        if (line.contains("NMEA") && line.size() > 1) { gpsState = line.at(1); gpsListed = true; break; }

    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (leap.contains("Not synchronised") || ref.startsWith("00000000")) {
        // "Still collecting" is true for a minute or two - not for hours.
        if (m_unsyncSinceMs == 0) m_unsyncSinceMs = now;
        const qint64 mins = (now - m_unsyncSinceMs) / 60000;
        if (mins >= 3)
            emit status(QString("Time: FAULT — the clock has had NO time source for %1 minutes; "
                                "GPS time is not reaching the time service").arg(mins));
        else
            emit status("Time: waiting — chrony is still collecting GPS samples (about 1 min after start)");
        return;
    }
    m_unsyncSinceMs = 0;
    if (gpsState == '+' || gpsState == '-') {
        emit status(QString("Time: OK — synced to internet time, GPS agrees and stands by  (%1)").arg(offset));
    } else if (gpsState == 'x' || gpsState == '~') {
        emit status(QString("Time: OK on internet time — GPS time rejected as inconsistent (%1)").arg(offset));
    } else if (!gpsListed) {
        emit status(QString("Time: on internet time — but the time service has NO GPS source: "
                            "GPS time is not reaching it, and will not take over offline  (%1)").arg(offset));
    } else {
        // listed but unusable ('?'): the GPS gives no usable time yet
        emit status(QString("Time: on internet time — GPS time is NOT usable yet by the time service; "
                            "it cannot take over offline until it is  (%1)").arg(offset));
    }
}

// Re-establish the GPS link after a drop. One attempt: re-bind rfcomm1, put
// the /dev/et-gps link back, restart gpsd (which opens the device and so
// brings the Bluetooth link up), then wait up to 15 s for it. Returns true
// once connected; on failure waits 10 s so the caller retries at a sane pace.
bool GpsMonitor::reconnect()
{
    if (m_channel < 0) m_channel = sdpFindChannel();
    if (m_channel >= 0 && !m_stop) {
        releaseRfcomm();
        if (bindRfcomm(m_channel)) {
            createSymlink();
            if (!startGpsd()) return false;            // said by startGpsd(); the caller tries again
            for (int i = 0; i < 15 && !m_stop; ++i) {
                QThread::sleep(1);
                if (rfcommConnected()) return true;
            }
        }
    }
    // Not back yet: pause before the next attempt (stop stays responsive).
    for (int i = 0; i < 10 && !m_stop; ++i) QThread::sleep(1);
    m_channel = -1;                      // re-run SDP next time, in case it changed
    return false;
}

void GpsMonitor::cleanup()
{
    emit status("Stopping gpsd...");
    stopGpsd();
    emit status("Removing /dev/et-gps symlink...");
    removeSymlink();
    emit status("Releasing rfcomm1...");
    releaseRfcomm();
    m_running = false;
    emit disconnected();
    emit finished();
}
