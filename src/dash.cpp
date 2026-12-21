#include <QApplication>
#include <QStringList>
#include <QWindow>

#include <gst/gst.h>
#include <unistd.h>

#include <chrono>
#include <thread>

#include "app/window.hpp"
#include "app/action.hpp"

int main(int argc, char *argv[])
{
    QApplication dash(argc, argv);
    gst_init(nullptr, nullptr);

    dash.setOrganizationName("openDsh");
    dash.setApplicationName("dash");
    dash.installEventFilter(ActionEventFilter::get_instance());

    QSize size = dash.primaryScreen()->size();
    QPoint pos = dash.primaryScreen()->geometry().topLeft();
    bool fullscreen = true;

    QSettings settings;
    DASH_LOG(info) << "loaded config: " << settings.fileName().toStdString();

    QStringList args = dash.arguments();
    if (args.size() > 2) {
        size = QSize(args.at(1).toInt(), args.at(2).toInt());
        if (args.size() > 4)
            pos = QPoint(args.at(3).toInt(), args.at(4).toInt());
        fullscreen = false;
    }
    else {
        settings.beginGroup("Window");
        if (settings.contains("size")) {
            size = settings.value("size").toSize();
            if (settings.contains("pos"))
                pos = settings.value("pos").toPoint();
            fullscreen = false;
        }
    }

    QPixmap pixmap(QPixmap(":/splash.png").scaledToHeight(size.height() / 2));
    QSplashScreen splash(pixmap);
    splash.setMask(pixmap.mask());
    splash.move(pos.x() + ((size.width() / 2) - (splash.width() / 2)), pos.y() + ((size.height() / 2) - (splash.height() / 2)));
    splash.show();
    dash.processEvents();

    MainWindow window(QRect(pos, size));
    window.setWindowIcon(QIcon(":/logo.png"));
    window.setWindowFlags(Qt::FramelessWindowHint);
    if (fullscreen)
        window.setWindowState(Qt::WindowFullScreen);

    window.show();
    splash.finish(&window);

    int ret = dash.exec();
    // Safety net for exit: if tearing down the pages hangs (a thread that doesn't stop), end the
    // process anyway after 5 s. Otherwise dash would linger without a window, audio could keep
    // playing, and systemd (Restart=always) would never restart it.
    std::thread([] {
        std::this_thread::sleep_for(std::chrono::seconds(5));
        DASH_LOG(warning) << "[dash] Shutdown hung for 5 s, exiting anyway.";
        _exit(0);
    }).detach();
    DASH_LOG(info) << "[dash] Exiting.";
    return ret;
}
