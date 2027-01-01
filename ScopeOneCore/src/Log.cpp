#include "scopeone/Log.h"

#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMutex>
#include <QMutexLocker>

#include <algorithm>
#include <deque>
#include <iterator>

namespace scopeone::core
{
    namespace
    {
        constexpr std::size_t kMaxEntries = 10000;

        QMutex g_mutex;
        std::deque<LogEntry> g_entries;
        quint64 g_sequence = 0;
        QFile g_file;
        QString g_directory;
        QtMessageHandler g_previousHandler = nullptr;

        QString levelName(QtMsgType type)
        {
            switch (type)
            {
            case QtDebugMsg: return QStringLiteral("DEBUG");
            case QtInfoMsg: return QStringLiteral("INFO");
            case QtWarningMsg: return QStringLiteral("WARNING");
            case QtCriticalMsg:
            case QtFatalMsg: return QStringLiteral("ERROR");
            }
            return QStringLiteral("INFO");
        }

        void handleMessage(QtMsgType type, const QMessageLogContext& context, const QString& message)
        {
            Log::write(levelName(type), QStringLiteral("scopeone"), message);
            if (g_previousHandler)
            {
                g_previousHandler(type, context, message);
            }
        }
    }

    Log* Log::instance()
    {
        static Log* const log = []()
        {
            qRegisterMetaType<LogEntry>();
            return new Log();
        }();
        return log;
    }

    void Log::install(const QString& directory)
    {
        bool opened = false;
        {
            QMutexLocker locker(&g_mutex);
            // A log is kept a year, as Micro-Manager keeps its CoreLogs for a set number of days, so
            // that what was done with the microscope can still be read long after
            const QDateTime expiry = QDateTime::currentDateTime().addYears(-1);
            for (const QFileInfo& entry : QDir(directory).entryInfoList(QDir::Dirs | QDir::Files | QDir::NoDotAndDotDot))
            {
                if (entry.lastModified() < expiry)
                {
                    entry.isDir() ? QDir(entry.filePath()).removeRecursively() : QFile::remove(entry.filePath());
                }
            }
            g_directory = QDir(directory).filePath(QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMddHHmmss")));
            QDir().mkpath(g_directory);
            g_file.setFileName(QDir(g_directory).filePath(QStringLiteral("ScopeOne.log")));
            opened = g_file.open(QIODevice::WriteOnly | QIODevice::Text);
        }
        instance();
        g_previousHandler = qInstallMessageHandler(handleMessage);
        if (!opened)
        {
            qWarning().noquote() << QStringLiteral("Cannot write the log file %1: %2")
                                        .arg(QDir::toNativeSeparators(g_file.fileName()), g_file.errorString());
        }
    }

    QString Log::directory()
    {
        QMutexLocker locker(&g_mutex);
        return g_directory;
    }

    void Log::write(const QString& level, const QString& source, const QString& message)
    {
        LogEntry entry{QDateTime::currentDateTimeUtc(), level, source, message};
        {
            QMutexLocker locker(&g_mutex);
            entry.sequence = ++g_sequence;
            if (g_entries.size() >= kMaxEntries)
            {
                g_entries.pop_front();
            }
            g_entries.push_back(entry);
            if (g_file.isOpen())
            {
                // Flushed at once, so the lines before a crash are in the file
                // Local time with its offset, as a time without it could not be matched with the UTC
                // times of actions.jsonl
                const QDateTime local = entry.time.toOffsetFromUtc(entry.time.toLocalTime().offsetFromUtc());
                g_file.write(QStringLiteral("%1 %2 [%3] %4\n")
                                 .arg(local.toString(Qt::ISODateWithMs), level, source, message)
                                 .toUtf8());
                g_file.flush();
            }
        }
        // Outside the lock, as a receiver that logs would otherwise wait on it forever
        emit instance()->entryAdded(entry);
    }

    QJsonObject Log::toJson(const LogEntry& entry)
    {
        QJsonObject object;
        object.insert(QStringLiteral("time"), entry.time.toString(Qt::ISODateWithMs));
        object.insert(QStringLiteral("level"), entry.level);
        object.insert(QStringLiteral("source"), entry.source);
        object.insert(QStringLiteral("message"), entry.message);
        // A client that polled with the time of the last entry got it again, with every entry of
        // the same millisecond, so it continues after the sequence instead
        object.insert(QStringLiteral("sequence"), static_cast<qint64>(entry.sequence));
        return object;
    }

    QList<LogEntry> Log::entries(const QDateTime& since, quint64 after) const
    {
        QMutexLocker locker(&g_mutex);
        QList<LogEntry> result;
        std::copy_if(g_entries.cbegin(), g_entries.cend(), std::back_inserter(result),
                     [&](const LogEntry& entry)
                     {
                         return (!since.isValid() || entry.time >= since) && entry.sequence > after;
                     });
        return result;
    }
}
