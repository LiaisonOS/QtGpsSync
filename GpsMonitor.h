#pragma once

#include <QObject>
#include <QProcess>

class GpsMonitor : public QObject
{
    Q_OBJECT

public:
    explicit GpsMonitor(const QString &mac, QObject *parent = nullptr);

public slots:
    void start();
    void stop();

signals:
    void status(const QString &msg);
    void connected();
    void disconnected();
    void finished();

private:
    QString  m_mac;
    bool     m_stop     = false;
    bool     m_running  = false;

    int     sdpFindChannel();
    bool    bindRfcomm(int channel);
    void    releaseRfcomm();
    void    createSymlink();
    void    removeSymlink();
    void    startGpsd();
    void    stopGpsd();
    bool    rfcommConnected();
    void    cleanup();
    void    notify(const QString &msg);
    // GPS Mode position reporting: the fix goes to QtDashboard (which owns
    // user.json and writes BOTH copies), same channel the one-shot Sync uses.
    void    sendPosition(double lat, double lon);
    void    reportTimeLock();             // is the clock following the GPS?
    bool    reconnect();                  // re-establish the link after a drop
    int     m_channel = -1;               // SDP channel of the GPS service
    bool    m_posSent   = false;
    double  m_sentLat   = 0.0;
    double  m_sentLon   = 0.0;
    qint64  m_sentAtMs  = 0;
};
