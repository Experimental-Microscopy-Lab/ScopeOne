#pragma once

#include <QFile>
#include <QMutex>
#include <QMutexLocker>
#include <QString>

#include <chrono>

// Latency bench: when SCOPEONE_PATH_FILE is set, writes "stage time_ns frame_index" for the stages a
// live frame passes, so the time between them can be measured per frame
namespace scopeone::core::internal
{
    inline void benchProbe(const char* stage, quint64 frameIndex)
    {
        static const QString path = qEnvironmentVariable("SCOPEONE_PATH_FILE");
        if (path.isEmpty())
        {
            return;
        }
        const qint64 nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                 std::chrono::system_clock::now().time_since_epoch())
                                 .count();
        static QMutex mutex;
        static QFile file(path);
        QMutexLocker locker(&mutex);
        if (!file.isOpen() && !file.open(QIODevice::Append | QIODevice::Text))
        {
            return;
        }
        file.write(QStringLiteral("%1 %2 %3\n").arg(QLatin1String(stage)).arg(nowNs).arg(frameIndex).toUtf8());
        file.flush();
    }
}
