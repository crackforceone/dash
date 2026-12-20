#pragma once

#include <algorithm>
#include <QDir>
#include <QFile>
#include <QString>
#include <QStringList>

// Finds a camera's capture node by its V4L2 name (what QCameraInfo shows as description, e.g.
// "ESP UVC Device: UVC CAM1"), fresh from sysfs. /dev/videoN numbers change when a USB camera is
// replugged (or when cameras enumerate in a different order at boot), so a stored /dev/videoN goes
// stale; the name doesn't. `match` is a case-insensitive substring of the name. Only index 0 is
// returned: UVC cameras have a second node (index 1) for metadata, which can't stream video.
// Returns "/dev/videoN", or an empty string if no such camera is plugged in.
inline QString dash_find_camera(const QString &match)
{
    if (match.trimmed().isEmpty())
        return QString();
    QDir dir("/sys/class/video4linux");
    QStringList nodes = dir.entryList(QStringList() << "video*", QDir::Dirs | QDir::System | QDir::NoDotAndDotDot);
    // video2 before video10
    std::sort(nodes.begin(), nodes.end(), [](const QString &a, const QString &b) {
        return a.mid(5).toInt() < b.mid(5).toInt();
    });
    for (const QString &node : nodes) {
        auto read = [&](const char *attr) {
            QFile f(dir.filePath(node + "/" + attr));
            return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()).trimmed() : QString();
        };
        const QString index = read("index");
        if (!index.isEmpty() && index != "0")
            continue;
        if (read("name").contains(match.trimmed(), Qt::CaseInsensitive))
            return "/dev/" + node;
    }
    return QString();
}
