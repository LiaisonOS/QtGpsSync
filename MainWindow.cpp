#include "Theme.h"
#include "MainWindow.h"
#include <QVBoxLayout>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <QHBoxLayout>
#include <QDateTime>
#include <QProcess>
#include <QTimer>
#include <QFont>
#include <QScrollBar>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QDir>
#include <QFileInfo>
#include <QRegularExpression>

MainWindow::MainWindow(QWidget *parent)
    : QMainWindow(parent)
{
    setWindowTitle("QtGpsSync — LiaisonOS");
    setMinimumSize(520, 520);
    setupUi();

    m_clockTimer = new QTimer(this);
    connect(m_clockTimer, &QTimer::timeout, this, &MainWindow::updateClock);
    m_clockTimer->start(100);
    updateClock();

    refreshDevices();
}

MainWindow::~MainWindow()
{
    // The workers are asked to stop and then WAITED for, however long their
    // clean-up takes (stopping the GPS service, giving the GPS link back,
    // freeing the Bluetooth port). Waiting 2 s only and going on destroyed a
    // worker that was still running - the program was aborted and the clean-up
    // never ran.
    if (m_syncer)     m_syncer->abort();
    if (m_gpsMonitor) m_gpsMonitor->stop();
    if (m_thread)     { m_thread->quit();    m_thread->wait(); }
    if (m_gpsThread)  { m_gpsThread->quit(); m_gpsThread->wait(); }

    // Notify Dashboard that QtGpsSync is closing — grid label returns to normal
    int fd = ::socket(AF_UNIX, SOCK_DGRAM, 0);
    if (fd >= 0) {
        struct sockaddr_un addr;
        memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        strncpy(addr.sun_path, "/tmp/et-gps-notify.sock", sizeof(addr.sun_path) - 1);
        const char *msg = "gps:closed";
        ::sendto(fd, msg, strlen(msg), 0, (struct sockaddr *)&addr, sizeof(addr));
        ::close(fd);
    }
}

void MainWindow::setupUi()
{
    QWidget *central = new QWidget(this);
    setCentralWidget(central);
    QVBoxLayout *root = new QVBoxLayout(central);
    root->setSpacing(10);
    root->setContentsMargins(14, 14, 14, 14);

    // ---- Live UTC clock ----
    QLabel *clockCaption = new QLabel("System Time (UTC)", this);
    clockCaption->setAlignment(Qt::AlignCenter);
    clockCaption->setStyleSheet("color: #666; font-size: 10px;");
    m_clockLabel = new QLabel("--:--:--", this);
    QFont clockFont = m_clockLabel->font();
    clockFont.setFamily("Monospace");
    clockFont.setPointSize(36);
    clockFont.setBold(true);
    m_clockLabel->setFont(clockFont);
    m_clockLabel->setAlignment(Qt::AlignCenter);
    m_clockLabel->setStyleSheet("color: #4ade80;");
    root->addWidget(clockCaption);
    root->addWidget(m_clockLabel);

    // ---- Device selector ----
    QHBoxLayout *devRow = new QHBoxLayout();
    m_deviceCombo = new QComboBox(this);
    m_refreshBtn  = new QPushButton("↻", this);
    m_refreshBtn->setFixedWidth(36);
    m_refreshBtn->setToolTip("Look again for USB and paired Bluetooth GPS");
    devRow->addWidget(new QLabel("GPS:", this));
    devRow->addWidget(m_deviceCombo, 1);
    devRow->addWidget(m_refreshBtn);
    root->addLayout(devRow);

    // ---- Buttons ----
    QHBoxLayout *btnRow = new QHBoxLayout();
    m_syncBtn     = new QPushButton("Sync GPS Time", this);
    m_gpsModeBtn  = new QPushButton("GPS Mode", this);
    m_abortBtn    = new QPushButton("Abort", this);
    m_abortBtn->setEnabled(false);
    m_syncBtn->setStyleSheet(
        "QPushButton { background-color: " + gpsTheme::accent() + "; color: #1a1a1a; font-weight: bold; }"
        "QPushButton:disabled { background-color: #555; color: #888; font-weight: bold; }");
    m_gpsModeBtn->setStyleSheet(
        "QPushButton { background-color: " + gpsTheme::accent() + "; color: #1a1a1a; font-weight: bold; }"
        "QPushButton:disabled { background-color: #555; color: #888; font-weight: bold; }");
    m_abortBtn->setStyleSheet(
        "QPushButton { background-color: #f87171; color: #1a1a1a; }"
        "QPushButton:disabled { background-color: #555; color: #888; }");
    m_syncBtn->setMinimumHeight(40);
    m_gpsModeBtn->setMinimumHeight(40);
    m_abortBtn->setMinimumHeight(40);
    btnRow->addWidget(m_syncBtn);
    btnRow->addWidget(m_gpsModeBtn);
    btnRow->addWidget(m_abortBtn);
    root->addLayout(btnRow);

    // ---- Status / fix ----
    m_statusLabel = new QLabel("Ready — select a GPS (USB or paired Bluetooth)", this);
    m_statusLabel->setStyleSheet("color: #9e9e9e; font-size: 11px;");
    m_fixLabel = new QLabel("", this);
    m_fixLabel->setStyleSheet("color: " + gpsTheme::accent() + "; font-size: 11px;");
    root->addWidget(m_statusLabel);
    root->addWidget(m_fixLabel);

    // ---- Log ----
    QLabel *logCaption = new QLabel("Session Log", this);
    logCaption->setStyleSheet("color: #666; font-size: 10px;");
    root->addWidget(logCaption);
    m_logView = new QTextEdit(this);
    m_logView->setReadOnly(true);
    m_logView->setFont(QFont("Monospace", 9));
    m_logView->setStyleSheet(
        "background: #111; color: #9dbfad; border: 1px solid #333; border-radius: 4px;");
    root->addWidget(m_logView, 1);

    connect(m_syncBtn,    &QPushButton::clicked, this, &MainWindow::onStartSync);
    connect(m_gpsModeBtn, &QPushButton::clicked, this, &MainWindow::onStartGpsMode);
    connect(m_abortBtn,   &QPushButton::clicked, this, &MainWindow::onAbort);
    connect(m_refreshBtn, &QPushButton::clicked, this, &MainWindow::refreshDevices);
}

void MainWindow::refreshDevices()
{
    m_deviceCombo->clear();

    // USB GPS: serial devices whose own USB name says GPS (u-blox dongles and
    // the like). Only those - a radio's CAT or KISS port is never offered here.
    QStringList seen;
    const QRegularExpression gpsName("u-?blox|gps|gnss", QRegularExpression::CaseInsensitiveOption);
    const QDir byId("/dev/serial/by-id");
    for (const QString &n : byId.entryList(QDir::System | QDir::Files | QDir::NoDotAndDotDot, QDir::Name)) {
        if (!gpsName.match(n).hasMatch()) continue;
        const QString real = QFileInfo(byId.absoluteFilePath(n)).canonicalFilePath();
        if (real.isEmpty() || seen.contains(real)) continue;
        seen << real;
        QString label = n;
        label.remove(QRegularExpression("^usb-")).remove(QRegularExpression("-if\\d+$")).replace('_', ' ');
        m_deviceCombo->addItem("USB GPS: " + label.left(40) + "  [" + QFileInfo(real).fileName() + "]",
                               "usb:" + byId.absoluteFilePath(n));
    }
    // A GPS the system already recognised (/dev/et-gps), e.g. a radio's own GPS.
    const QString sysGps = QFileInfo("/dev/et-gps").canonicalFilePath();
    if (!sysGps.isEmpty() && !sysGps.contains("rfcomm") && !seen.contains(sysGps)) {
        seen << sysGps;
        m_deviceCombo->addItem("USB GPS: recognised by the system  [" + QFileInfo(sysGps).fileName() + "]",
                               "usb:" + sysGps);
    }

    // The paired Bluetooth devices are asked for BESIDE the window: on a
    // computer with no Bluetooth the question takes 10 s to fail, and the
    // window used to be frozen all that time. The USB entries are already in.
    if (m_btLookup) { m_btLookup->disconnect(this); m_btLookup->kill(); m_btLookup->deleteLater(); }
    QProcess *proc = new QProcess(this);
    m_btLookup = proc;
    QTimer *limit = new QTimer(proc);
    limit->setSingleShot(true);
    auto done = [this, proc](bool answered) {
        if (m_btLookup != proc) return;
        m_btLookup = nullptr;
        const QString out = answered ? QString::fromUtf8(proc->readAllStandardOutput()) : QString();
        proc->deleteLater();
        int added = 0;
        for (const QString &line : out.split('\n')) {
            QStringList parts = line.trimmed().split(' ', Qt::SkipEmptyParts);
            if (parts.size() >= 3 && parts[0] == "Device") {
                QString mac  = parts[1];
                QString name = parts.mid(2).join(' ');
                m_deviceCombo->addItem("Bluetooth: " + name + "  [" + mac + "]", mac);
                ++added;
            }
        }
        if (!answered) log("▸ Bluetooth did not answer — no Bluetooth GPS is listed", "#fbbf24");
        if (m_deviceCombo->count() == 0)
            m_deviceCombo->addItem("No GPS found (USB or paired Bluetooth)");
    };
    connect(proc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
            [done](int, QProcess::ExitStatus) { done(true); });
    connect(proc, &QProcess::errorOccurred, this, [done](QProcess::ProcessError e) {
        if (e == QProcess::FailedToStart) done(false); });
    connect(limit, &QTimer::timeout, this, [proc, done]() { proc->kill(); done(false); });
    limit->start(10000);
    proc->start("bluetoothctl", {"devices", "Paired"});
}

void MainWindow::updateClock()
{
    QDateTime now = QDateTime::currentDateTimeUtc();
    m_clockLabel->setText(now.toString("HH:mm:ss"));
}

void MainWindow::log(const QString &msg, const QString &color)
{
    m_logView->append(
        QString("<span style='color:%1;'>%2</span>").arg(color, msg.toHtmlEscaped()));
    m_logView->verticalScrollBar()->setValue(m_logView->verticalScrollBar()->maximum());
}

void MainWindow::setRunning(bool running)
{
    m_syncBtn->setEnabled(!running);
    m_gpsModeBtn->setEnabled(!running);
    m_abortBtn->setEnabled(running);
    m_deviceCombo->setEnabled(!running);
    m_refreshBtn->setEnabled(!running);
    m_clockLabel->setStyleSheet(running ? "color: " + gpsTheme::accent() + ";" : "color: #4ade80;");
}

void MainWindow::setGpsMode(bool active)
{
    m_syncBtn->setEnabled(!active);
    m_abortBtn->setEnabled(false);
    m_deviceCombo->setEnabled(!active);
    m_refreshBtn->setEnabled(!active);

    if (active) {
        m_gpsModeBtn->setText("Stop GPS");
        m_gpsModeBtn->setStyleSheet(
            "QPushButton { background-color: #f87171; color: #1a1a1a; font-weight: bold; }"
            "QPushButton:disabled { background-color: #555; color: #888; font-weight: bold; }");
        disconnect(m_gpsModeBtn, &QPushButton::clicked, this, &MainWindow::onStartGpsMode);
        connect(m_gpsModeBtn,    &QPushButton::clicked, this, &MainWindow::onStopGpsMode);
        m_clockLabel->setStyleSheet("color: #4ade80;");
    } else {
        m_gpsModeBtn->setText("GPS Mode");
        m_gpsModeBtn->setStyleSheet(
            "QPushButton { background-color: " + gpsTheme::accent() + "; color: #1a1a1a; font-weight: bold; }"
            "QPushButton:disabled { background-color: #555; color: #888; font-weight: bold; }");
        disconnect(m_gpsModeBtn, &QPushButton::clicked, this, &MainWindow::onStopGpsMode);
        connect(m_gpsModeBtn,    &QPushButton::clicked, this, &MainWindow::onStartGpsMode);
        m_gpsModeBtn->setEnabled(true);
        m_clockLabel->setStyleSheet("color: #4ade80;");
    }
}

// ---- Sync GPS Time ----

void MainWindow::onStartSync()
{
    QString mac = m_deviceCombo->currentData().toString();
    if (mac.isEmpty()) { m_statusLabel->setText("No device selected"); return; }

    m_logView->clear();
    m_fixLabel->setText("");
    m_statusLabel->setText("Connecting...");
    setRunning(true);
    log(QString("▸ Starting sync with %1").arg(m_deviceCombo->currentText()));

    m_thread = new QThread(this);
    m_syncer = new GpsSyncer(mac);
    m_syncer->moveToThread(m_thread);

    connect(m_thread,  &QThread::started,        m_syncer, &GpsSyncer::run);
    connect(m_syncer,  &GpsSyncer::status,       this,     &MainWindow::onSyncStatus);
    connect(m_syncer,  &GpsSyncer::finished,     this,     &MainWindow::onSyncFinished);
    connect(m_syncer,  &GpsSyncer::verifyResult, this,     &MainWindow::onVerifyResult);
    connect(m_syncer,  &GpsSyncer::finished,     m_thread, &QThread::quit);
    connect(m_thread,  &QThread::finished,        m_syncer, &QObject::deleteLater);
    connect(m_thread,  &QThread::finished,        m_thread, &QObject::deleteLater);

    m_thread->start();
}

void MainWindow::onAbort()
{
    // Abort stops WHATEVER is running: a sync, or GPS Mode that is still
    // starting (Abort is the button shown then, and it used to leave it going).
    if (m_syncer)     m_syncer->abort();
    if (m_gpsMonitor) m_gpsMonitor->stop();
    log("▸ Aborting — waiting for it to stop...", "#fbbf24");
    m_statusLabel->setText("Aborting...");
    // The buttons come back when the worker has REALLY ended (it can take up
    // to 15 s in a Bluetooth lookup). Giving them back at once let a second
    // sync start over the first.
    m_abortBtn->setEnabled(false);
    if (!m_syncer && !m_gpsMonitor) { setRunning(false); m_statusLabel->setText("Aborted"); }
}

void MainWindow::onSyncStatus(const QString &msg)
{
    log("▸ " + msg);
    m_statusLabel->setText(msg.left(70));
}

void MainWindow::onVerifyResult(long deltaMs)
{
    if (deltaMs <= 500 && deltaMs >= -500)
        log(QString("✓ Verification OK — clock within %1 ms of GPS").arg(qAbs(deltaMs)), "#4ade80");
    else
        log(QString("⚠ Correction applied: the clock was still %1%2 ms off").arg(deltaMs > 0 ? "+" : "").arg(deltaMs), "#fbbf24");
}

QString MainWindow::realUserHome()
{
    const char *sudoUser = qgetenv("SUDO_USER").constData();
    if (sudoUser && strlen(sudoUser) > 0)
        return QString("/home/%1").arg(sudoUser);
    return QDir::homePath();
}

void MainWindow::notifyDashboard(const RmcFix &fix, const QString &grid)
{
    // Send JSON to QtDashboard via /tmp/et-gps-notify.sock
    // Dashboard owns user.json — it saves the grid, not us.
    QJsonObject obj;
    obj["grid"] = grid;
    obj["lat"]  = fix.lat;
    obj["lon"]  = fix.lon;
    QByteArray data = QJsonDocument(obj).toJson(QJsonDocument::Compact);

    int fd = ::socket(AF_UNIX, SOCK_DGRAM, 0);
    if (fd < 0) return;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, "/tmp/et-gps-notify.sock", sizeof(addr.sun_path) - 1);
    ::sendto(fd, data.constData(), data.size(), 0,
             (struct sockaddr *)&addr, sizeof(addr));
    ::close(fd);
    log(QString("▸ Grid sent to Dashboard: %1").arg(grid));
}

void MainWindow::onSyncFinished(bool success, const RmcFix &fix, long code)
{
    // Only the sync that is running now is answered (an old one ending late
    // must not report over a new one).
    if (m_syncer && sender() != m_syncer) return;
    setRunning(false);
    m_thread = nullptr;
    m_syncer = nullptr;

    if (code == -1 && !success) {
        // Stopped by the operator: said as that - not as a timeout, and no
        // position is sent anywhere.
        m_statusLabel->setText("Aborted");
        m_clockLabel->setStyleSheet("color: #fbbf24;");
        log("▸ Aborted — the clock was not changed, nothing was sent", "#fbbf24");
        return;
    }

    // Grid save runs independently of clock-set. The GPS Sync flow has two
    // distinct results — we did/didn't set the clock, AND we did/didn't
    // fix the position. Historically we only pushed the grid on full
    // success, which meant a clock-set failure (large wall/GPS delta ⇒
    // Phase 2 timeout) silently dropped the grid too. If GpsSyncer got
    // any valid fix at all, tell Dashboard so at least the grid updates.
    if (fix.valid) {
        QString grid = NmeaParser::toGrid(fix.lat, fix.lon);
        m_fixLabel->setText(QString("Lat: %1  Lon: %2  Grid: %3")
            .arg(fix.lat, 0, 'f', 5).arg(fix.lon, 0, 'f', 5).arg(grid));
        notifyDashboard(fix, grid);
        if (success && code == 1) {
            m_statusLabel->setText("Clock set — NOT verified");
            m_clockLabel->setStyleSheet("color: #fbbf24;");
            log(QString("⚠ Clock set but not verified (no further GPS second was read) — Grid: %1").arg(grid), "#fbbf24");
        } else if (success) {
            m_statusLabel->setText("Sync complete");
            m_clockLabel->setStyleSheet("color: #4ade80;");
            log(QString("✓ Sync complete — Grid: %1").arg(grid), "#4ade80");
        } else {
            m_statusLabel->setText("Clock sync failed — grid updated");
            m_clockLabel->setStyleSheet("color: #fbbf24;");
            log(QString("⚠ Clock not set, but Grid pushed to Dashboard: %1")
                    .arg(grid), "#fbbf24");
        }
    } else {
        m_statusLabel->setText("Sync failed");
        m_clockLabel->setStyleSheet("color: #f87171;");
        log("✗ Sync failed — no valid GPS fix", "#f87171");
    }
}

// ---- GPS Continuous Mode ----

void MainWindow::onStartGpsMode()
{
    QString mac = m_deviceCombo->currentData().toString();
    if (mac.isEmpty()) { m_statusLabel->setText("No device selected"); return; }

    m_logView->clear();
    m_fixLabel->setText("");
    m_statusLabel->setText("Starting GPS mode...");
    setRunning(true);
    log(QString("▸ Starting GPS mode with %1").arg(m_deviceCombo->currentText()));

    m_gpsThread  = new QThread(this);
    m_gpsMonitor = new GpsMonitor(mac);
    m_gpsMonitor->moveToThread(m_gpsThread);

    connect(m_gpsThread,   &QThread::started,      m_gpsMonitor, &GpsMonitor::start);
    connect(m_gpsMonitor,  &GpsMonitor::status,    this,         &MainWindow::onGpsStatus);
    connect(m_gpsMonitor,  &GpsMonitor::connected, this,         &MainWindow::onGpsConnected);
    connect(m_gpsMonitor,  &GpsMonitor::disconnected, this,      &MainWindow::onGpsDisconnected);
    connect(m_gpsMonitor,  &GpsMonitor::failed,    this,         &MainWindow::onGpsFailed);
    connect(m_gpsMonitor,  &GpsMonitor::finished,  m_gpsThread,  &QThread::quit);
    connect(m_gpsThread,   &QThread::finished,     m_gpsMonitor, &QObject::deleteLater);
    connect(m_gpsThread,   &QThread::finished,     m_gpsThread,  &QObject::deleteLater);

    m_gpsThread->start();
}

void MainWindow::onStopGpsMode()
{
    if (m_gpsMonitor) {
        m_gpsMonitor->stop();
        log("▸ Stopping GPS mode...", "#fbbf24");
        m_statusLabel->setText("Stopping GPS...");
    }
}

void MainWindow::onGpsStatus(const QString &msg)
{
    log("▸ " + msg);
    m_statusLabel->setText(msg.left(70));
}

void MainWindow::onGpsConnected()
{
    setRunning(false);
    setGpsMode(true);
    log("✓ GPS mode active — gpsd running on /dev/et-gps", "#4ade80");
    m_statusLabel->setText("GPS mode active");
}

void MainWindow::onGpsDisconnected()
{
    setRunning(false);
    setGpsMode(false);
    m_gpsThread  = nullptr;
    m_gpsMonitor = nullptr;
    log("✓ GPS mode stopped", "#9dbfad");
    m_statusLabel->setText("GPS mode stopped");
}

void MainWindow::onGpsFailed(const QString &why)
{
    // GPS Mode could not start: the window is given back (it used to stay
    // locked with only Abort working), and nothing is left pointing at a
    // worker that is gone.
    setRunning(false);
    setGpsMode(false);
    m_gpsThread  = nullptr;
    m_gpsMonitor = nullptr;
    log("✗ GPS mode did not start — " + why, "#f87171");
    m_statusLabel->setText("GPS mode did not start");
}
