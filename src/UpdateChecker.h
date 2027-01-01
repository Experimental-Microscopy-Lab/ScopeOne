#pragma once

#include <QObject>
#include <QString>
#include <QUrl>

#include <functional>

class QProcess;
class QTimer;

namespace scopeone::ui
{
    // Asks GitHub for the latest release of ScopeOne and tells whether it is newer than the
    // running version, and downloads its installer. The requests are made by curl, which Windows 10
    // and later, Linux and macOS ship with, so the application does not need a TLS library of its
    // own, and an installer goes from curl to the disk without passing through the application.
    class UpdateChecker : public QObject
    {
        Q_OBJECT

    public:
        explicit UpdateChecker(QObject* parent = nullptr);

        // Starts a check. Does nothing while one is running.
        void check();
        bool isChecking() const { return m_process != nullptr; }

        // True when the version in latest, such as "v1.5.1020", is newer than current, such as
        // "1.5.1012". Versions are compared number by number.
        static bool isNewer(const QString& latest, const QString& current);

        // Whether the Windows installer made this copy. Only the installer writes its uninstaller
        // beside the application, so a copy from the zip has none, and neither has Linux or macOS.
        static bool isInstalledCopy();

        // Downloads the installer of a release, such as "1.5.261214", that fits this build. Ends in
        // downloadFinished, downloadFailed or downloadCancelled, and only then can be called again.
        void download(const QString& version);
        void cancelDownload();

        // Starts a downloaded installer over this copy. Windows asks for administrator rights.
        static void startInstaller(const QString& installerPath);
        // Deletes the installer that an update left behind
        static void removeDownloads();

    signals:
        void updateAvailable(const QString& version, const QUrl& releaseUrl);
        void upToDate(const QString& version);
        void failed(const QString& message);
        void downloadProgress(qint64 received, qint64 total);
        // The file is complete and has the checksum that GitHub gives for it
        void downloadFinished(const QString& installerPath);
        void downloadFailed(const QString& message);
        void downloadCancelled();

    private:
        // Runs curl and hands its output to done, with an error that is empty on success
        QProcess* startCurl(const QStringList& arguments,
                            std::function<void(const QByteArray& output, const QString& error)> done);
        void handleLatestRelease(const QByteArray& output, const QString& error);
        void handleReleaseFiles(const QByteArray& json);
        void verifyDownload();
        void endDownload(const QString& error);

        QProcess* m_process{nullptr};
        QProcess* m_downloadProcess{nullptr};
        QTimer* m_progressTimer{nullptr};
        QString m_installerPath;
        qint64 m_installerSize{0};
        QByteArray m_installerSha256;
        bool m_cancelRequested{false};
    };
}
