#include "UpdateChecker.h"

#include "AppVersion.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QTimer>
#include <QtConcurrent>
#include <algorithm>

namespace scopeone::ui
{
    namespace
    {
        // The page of the latest release redirects to the page of its tag. Reading the redirect
        // needs no account and does not count against the limit of the GitHub API, which is shared
        // by everyone behind the same address.
        constexpr auto kLatestReleaseUrl =
            "https://github.com/Experimental-Microscopy-Lab/ScopeOne/releases/latest";
        // The files of one release with their sizes and checksums, asked for only to download one
        constexpr auto kReleaseApiUrl =
            "https://api.github.com/repos/Experimental-Microscopy-Lab/ScopeOne/releases/tags/v%1";

        QDir downloadFolder()
        {
            return QDir(QDir(QStandardPaths::writableLocation(QStandardPaths::CacheLocation))
                            .filePath(QStringLiteral("update")));
        }

        // The numbers of a version such as "v1.5.1012"
        QList<int> versionNumbers(const QString& version)
        {
            QList<int> numbers;
            static const QRegularExpression digits(QStringLiteral("\\d+"));
            auto matches = digits.globalMatch(version);
            while (matches.hasNext())
            {
                numbers.append(matches.next().captured().toInt());
            }
            return numbers;
        }
    }

    UpdateChecker::UpdateChecker(QObject* parent)
        : QObject(parent)
        , m_progressTimer(new QTimer(this))
    {
        // curl writes the file itself, so its size tells how far the download is
        m_progressTimer->setInterval(200);
        connect(m_progressTimer, &QTimer::timeout, this, [this]()
        {
            emit downloadProgress(QFileInfo(m_installerPath).size(), m_installerSize);
        });
    }

    bool UpdateChecker::isNewer(const QString& latest, const QString& current)
    {
        const QList<int> a = versionNumbers(latest);
        const QList<int> b = versionNumbers(current);
        if (a.isEmpty() || b.isEmpty())
        {
            return false;
        }
        const int count = qMax(a.size(), b.size());
        for (int index = 0; index < count; ++index)
        {
            const int left = index < a.size() ? a.at(index) : 0;
            const int right = index < b.size() ? b.at(index) : 0;
            if (left != right)
            {
                return left > right;
            }
        }
        return false;
    }

    QProcess* UpdateChecker::startCurl(const QStringList& arguments,
                                       std::function<void(const QByteArray&, const QString&)> done)
    {
        auto* process = new QProcess(this);
        connect(process, &QProcess::finished, this,
                [process, done](int exitCode, QProcess::ExitStatus status)
                {
                    process->deleteLater();
                    QString error;
                    if (status != QProcess::NormalExit || exitCode != 0)
                    {
                        error = QString::fromLocal8Bit(process->readAllStandardError()).trimmed();
                        if (error.isEmpty())
                        {
                            error = tr("The request failed (curl exit code %1).").arg(exitCode);
                        }
                    }
                    done(process->readAllStandardOutput(), error);
                });
        // Queued, as start() itself can report this, before the caller has the process
        connect(process, &QProcess::errorOccurred, this,
                [process, done](QProcess::ProcessError error)
                {
                    if (error == QProcess::FailedToStart)
                    {
                        process->deleteLater();
                        done({}, tr("curl is not available, so GitHub cannot be reached."));
                    }
                },
                Qt::QueuedConnection);
        process->start(QStringLiteral("curl"),
                       QStringList{QStringLiteral("--silent"),
                                   QStringLiteral("--show-error"),
                                   QStringLiteral("-A"), QStringLiteral("ScopeOne/%1").arg(
                                       QStringLiteral(SCOPEONE_APP_VERSION_STRING))} + arguments);
        return process;
    }

    void UpdateChecker::check()
    {
        if (m_process)
        {
            return;
        }
        // The redirect is not followed. curl prints where it points to and nothing else.
        m_process = startCurl({QStringLiteral("--max-time"), QStringLiteral("15"),
                               QStringLiteral("-o"), QStringLiteral("-"),
                               QStringLiteral("-w"), QStringLiteral("%{redirect_url}"),
                               QString::fromLatin1(kLatestReleaseUrl)},
                              [this](const QByteArray& output, const QString& error)
                              {
                                  m_process = nullptr;
                                  handleLatestRelease(output, error);
                              });
    }

    void UpdateChecker::handleLatestRelease(const QByteArray& output, const QString& error)
    {
        if (!error.isEmpty())
        {
            emit failed(error);
            return;
        }
        // Where the latest release page redirects to, ending in the tag, such as .../releases/tag/v1.5.1012.
        // curl prints the page itself too when there is no redirect, so only the end of the output counts.
        const QString output_text = QString::fromUtf8(output).trimmed();
        static const QRegularExpression tagUrl(QStringLiteral("(https://github\\.com/[^\\s\"'<>]*/releases/tag/([^\\s/\"'<>?#]+))$"));
        const QRegularExpressionMatch match = tagUrl.match(output_text);
        if (!match.hasMatch())
        {
            emit failed(tr("GitHub did not point to a release."));
            return;
        }
        const QString tag = match.captured(2);
        const QString releasePage = match.captured(1);
        const QString current = QStringLiteral(SCOPEONE_APP_VERSION_STRING);
        if (isNewer(tag, current))
        {
            QString version = tag;
            if (version.startsWith(QLatin1Char('v')))
            {
                version.remove(0, 1);
            }
            emit updateAvailable(version, QUrl(releasePage));
        }
        else
        {
            emit upToDate(current);
        }
    }

    bool UpdateChecker::isInstalledCopy()
    {
        return QFileInfo::exists(QDir(QCoreApplication::applicationDirPath())
                                     .filePath(QStringLiteral(SCOPEONE_UNINSTALLER_NAME)));
    }

    void UpdateChecker::download(const QString& version)
    {
        m_cancelRequested = false;
        m_installerPath = downloadFolder().filePath(
            QStringLiteral("ScopeOne-%1-%2.exe").arg(version, QStringLiteral(SCOPEONE_PACKAGE_PLATFORM)));
        m_downloadProcess = startCurl({QStringLiteral("--fail"),
                                       QStringLiteral("--max-time"), QStringLiteral("15"),
                                       QString::fromLatin1(kReleaseApiUrl).arg(version)},
                                      [this](const QByteArray& output, const QString& error)
                                      {
                                          m_downloadProcess = nullptr;
                                          if (m_cancelRequested || !error.isEmpty())
                                          {
                                              endDownload(error);
                                              return;
                                          }
                                          handleReleaseFiles(output);
                                      });
    }

    void UpdateChecker::cancelDownload()
    {
        m_cancelRequested = true;
        if (m_downloadProcess)
        {
            m_downloadProcess->kill();
        }
    }

    // Finds the installer among the files of the release and downloads it
    void UpdateChecker::handleReleaseFiles(const QByteArray& json)
    {
        const QString fileName = QFileInfo(m_installerPath).fileName();
        const QJsonArray files = QJsonDocument::fromJson(json).object().value(QStringLiteral("assets")).toArray();
        const auto file = std::find_if(files.cbegin(), files.cend(), [&fileName](const QJsonValue& value)
        {
            return value[QStringLiteral("name")].toString() == fileName;
        });
        if (file == files.cend())
        {
            endDownload(tr("The release has no %1.").arg(fileName));
            return;
        }
        m_installerSize = (*file)[QStringLiteral("size")].toInteger();
        m_installerSha256 = QByteArray::fromHex(
            (*file)[QStringLiteral("digest")].toString().section(QLatin1Char(':'), 1).toLatin1());
        if (m_installerSha256.isEmpty())
        {
            endDownload(tr("The release has no checksum for %1.").arg(fileName));
            return;
        }

        // Already downloaded, and the installation was then declined in the question of Windows
        if (QFileInfo(m_installerPath).size() == m_installerSize)
        {
            verifyDownload();
            return;
        }
        // A connection that stays below 1000 bytes/s for 30 s counts as lost
        m_downloadProcess = startCurl({QStringLiteral("--fail"), QStringLiteral("--location"),
                                       QStringLiteral("--connect-timeout"), QStringLiteral("15"),
                                       QStringLiteral("--speed-limit"), QStringLiteral("1000"),
                                       QStringLiteral("--speed-time"), QStringLiteral("30"),
                                       QStringLiteral("--create-dirs"),
                                       QStringLiteral("-o"), m_installerPath,
                                       (*file)[QStringLiteral("browser_download_url")].toString()},
                                      [this](const QByteArray&, const QString& error)
                                      {
                                          m_downloadProcess = nullptr;
                                          m_progressTimer->stop();
                                          if (m_cancelRequested || !error.isEmpty())
                                          {
                                              endDownload(error);
                                              return;
                                          }
                                          verifyDownload();
                                      });
        m_progressTimer->start();
    }

    // Reads the whole file, so it runs on a worker thread
    void UpdateChecker::verifyDownload()
    {
        auto* watcher = new QFutureWatcher<QByteArray>(this);
        connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher]()
        {
            watcher->deleteLater();
            endDownload(watcher->result() == m_installerSha256
                            ? QString()
                            : tr("The downloaded file is damaged, its checksum is wrong."));
        });
        watcher->setFuture(QtConcurrent::run([path = m_installerPath]()
        {
            QFile file(path);
            QCryptographicHash hash(QCryptographicHash::Sha256);
            return file.open(QIODevice::ReadOnly) && hash.addData(&file) ? hash.result() : QByteArray();
        }));
    }

    void UpdateChecker::endDownload(const QString& error)
    {
        if (!m_cancelRequested && error.isEmpty())
        {
            emit downloadFinished(m_installerPath);
            return;
        }
        QFile::remove(m_installerPath);
        if (m_cancelRequested)
        {
            emit downloadCancelled();
            return;
        }
        emit downloadFailed(error);
    }

    void UpdateChecker::startInstaller(const QString& installerPath)
    {
        QProcess installer;
        installer.setProgram(installerPath);
#ifdef Q_OS_WIN
        // NSIS takes the folder as the last argument and without quotes, also when it has spaces.
        // /UPDATE is read by the script in CMakeLists.txt.
        installer.setNativeArguments(QStringLiteral("/UPDATE /D=%1").arg(
            QDir::toNativeSeparators(QCoreApplication::applicationDirPath())));
#endif
        // For a program that needs administrator rights, Qt has Windows ask for them
        if (!installer.startDetached())
        {
            qWarning().noquote() << QStringLiteral("Could not start the installer %1: %2")
                                        .arg(installerPath, installer.errorString());
        }
    }

    void UpdateChecker::removeDownloads()
    {
        downloadFolder().removeRecursively();
    }
}
