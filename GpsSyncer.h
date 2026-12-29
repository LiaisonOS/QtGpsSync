#pragma once

#include <QObject>
#include <QSerialPort>
#include <atomic>
#include "NmeaParser.h"

class GpsSyncer : public QObject
{
    Q_OBJECT

public:
    explicit GpsSyncer(const QString &mac, QObject *parent = nullptr);

public slots:
    void run();
    void abort();

signals:
    void status(const QString &msg);
    // `code`: 0 normal, -1 stopped by the operator (Abort), 1 clock set but not verified.
    void finished(bool success, const RmcFix &fix, long code);
    void verifyResult(long deltaMs);     // clock minus GPS, in MILLISECONDS

private:
    QString      m_mac;
    std::atomic<bool> m_abort{false};   // written by the window's thread, read here
    QSerialPort *m_serial = nullptr;
    QByteArray   m_buf;                  // what was read and not yet handed out (kept between calls)
    bool         m_lost   = false;       // the GPS went away while reading (unplugged, link dropped)
    bool         m_usb    = false;

    bool    bindRfcomm(int channel);
    void    releaseRfcomm();
    int     sdpFindChannel();
    QString readLine(int timeoutMs = 2000);
    bool    setSystemClock(time_t epoch, long subsecUs);
    QString writeHardwareClock();        // "" when the hardware clock was set, else the reason
    void    endRun(bool success, const RmcFix &fix, long code);   // close, release, finished

public:
    // The RFCOMM channel of the phone's GPS service in the text `sdptool browse`
    // prints, and its name. -1 when there is none. Used by GPS Mode too.
    static int sdpChannel(const QString &sdptoolOutput, QString *nameOut = nullptr);
};
