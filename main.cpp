#include <QApplication>
#include <QLockFile>
#include <QProcess>
#include "MainWindow.h"
#include "NmeaParser.h"

int main(int argc, char *argv[])
{
    qRegisterMetaType<RmcFix>("RmcFix");

    QApplication app(argc, argv);
    app.setApplicationName("QtGpsSync");
    app.setApplicationVersion("1.0.0");
    app.setOrganizationName("LiaisonOS");

    // ONE window on this computer. A second copy starting a sync stopped the
    // GPS service, or freed the Bluetooth port, under GPS Mode running in the
    // first. The second copy brings the first one forward and leaves.
    QLockFile lock("/tmp/li-qtgpssync.lock");
    lock.setStaleLockTime(0);              // a lock is only stale when its owner is gone
    if (!lock.tryLock(0)) {
        QProcess::startDetached("wmctrl", {"-x", "-a", "QtGpsSync"});
        return 0;
    }

    MainWindow w;
    w.show();

    return app.exec();
}
