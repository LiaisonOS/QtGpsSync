#include "GpsMonitor.h"
#include "NmeaParser.h"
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

    QString output = proc.readAllStandardOutput();
    QStringList serviceNames = {"LiaisonGPS", "Serial Port"};
    QMap<QString, int> found;
    QString inService;

    for (const QString &line : output.split('\n')) {
        for (const QString &name : serviceNames) {
            if (line.contains(name)) inService = name;
        }
        if (!inService.isEmpty() && line.contains("Channel:")) {
            int ch = line.trimmed().split(' ').last().toInt();
            if (!found.contains(inService)) found[inService] = ch;
            inService.clear();
        }
    }

    for (const QString &name : serviceNames) {
        if (found.contains(name)) {
            emit status(QString("SDP: found '%1' on channel %2").arg(name).arg(found[name]));
            return found[name];
        }
    }
    return -1;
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
    QProcess::execute("sudo", {"ln", "-sf", RFCOMM_DEV, ET_GPS_LINK});
}

void GpsMonitor::removeSymlink()
{
    QProcess::execute("sudo", {"rm", "-f", ET_GPS_LINK});
}

// The GPS service (gpsd) is started and stopped HERE, by the operator's own
// Start/Stop - no script, no automatic start when something is plugged in.
void GpsMonitor::startGpsd()
{
    if (isUsb()) {
        // The USB device is already there: start the service on it now.
        QProcess::startDetached(SYSTEMCTL, {"restart", "gpsd"});
        return;
    }
    // Bluetooth: same timing as before (5 s for the link, then the service),
    // without blocking this thread.
    QProcess::startDetached("/bin/sh", {"-c", "sleep 5; exec " SYSTEMCTL " restart gpsd"});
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
    if (channel < 0 || m_stop) {
        emit status("ERROR: Could not find GPS service via SDP");
        emit finished();
        return;
    }

    // Bind rfcomm
    emit status(QString("Binding rfcomm1 to %1 channel %2...").arg(m_mac).arg(channel));
    releaseRfcomm();
    if (!bindRfcomm(channel) || m_stop) {
        emit status("ERROR: rfcomm bind failed");
        emit finished();
        return;
    }

    // Symlink + gpsd
    emit status("Creating /dev/et-gps symlink...");
    createSymlink();
    emit status("Starting gpsd...");
    startGpsd();

    // Wait for rfcomm to become active (up to 30s)
    emit status("Waiting for GPS connection...");
    for (int i = 0; i < 30 && !m_stop; i++) {
        if (rfcommConnected()) break;
        QThread::sleep(1);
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
    QProcess::execute("sudo", {"/bin/systemctl", "restart", "chrony"});
    emit status("Time: chrony restarted — following GPS time");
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
    double fixLat = 0.0, fixLon = 0.0;
    if (gp.waitForFinished(9000)) {
        QString out = gp.readAllStandardOutput();
        for (const QString &line : out.split('\n')) {
            if (line.contains("\"class\":\"TPV\"") && line.contains("\"time\"")) {
                hasFix = true;
                // Keep the LAST 2D/3D position in this batch (freshest).
                const QJsonObject tpv = QJsonDocument::fromJson(line.toUtf8()).object();
                if (tpv.value("mode").toInt() >= 2
                    && tpv.contains("lat") && tpv.contains("lon")) {
                    fixLat = tpv.value("lat").toDouble();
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
        emit status("GPS: no fix — signal lost");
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
        QProcess::execute("sudo", {"ln", "-sf", real, ET_GPS_LINK});
        m_madeLink = true;
    }
    if (QFileInfo(ET_GPS_LINK).canonicalFilePath() != real) {
        emit status("ERROR: could not point /dev/et-gps at the USB GPS");
        emit finished();
        return;
    }
    emit status("Starting gpsd...");
    startGpsd();

    m_running = true;
    emit status("GPS mode active — USB GPS " + real);
    QProcess::execute("sudo", {"/bin/systemctl", "restart", "chrony"});
    emit status("Time: chrony restarted — following GPS time");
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
        emit status(QString("Time: locked to GPS  (%1)").arg(offset));
        return;
    }

    // Not on GPS: say WHY, so a healthy clock never reads as a fault.
    // State of the NMEA line in `chronyc sources`: * selected, + combined,
    // - not combined, ? unusable/collecting, x falseticker, ~ too variable.
    QChar gpsState = '?';
    for (const QString &line : run({"-n", "sources"}).split('\n'))
        if (line.contains("NMEA") && line.size() > 1) { gpsState = line.at(1); break; }

    if (leap.contains("Not synchronised") || ref.startsWith("00000000")) {
        emit status("Time: waiting — chrony is still collecting GPS samples (about 1 min after start)");
    } else if (gpsState == '+' || gpsState == '-') {
        emit status(QString("Time: OK — synced to internet time, GPS agrees and stands by  (%1)").arg(offset));
    } else if (gpsState == 'x' || gpsState == '~') {
        emit status(QString("Time: OK on internet time — GPS time rejected as inconsistent (%1)").arg(offset));
    } else {
        emit status(QString("Time: OK — synced to internet time; GPS takes over when offline  (%1)").arg(offset));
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
            startGpsd();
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
